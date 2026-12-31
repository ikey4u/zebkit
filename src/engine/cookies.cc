// Persistent network cookies for a profile, using Chromium's encrypted store.
#include "zebkit/engine/cookies.h"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

#include <cstdio>
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/run_loop.h"
#include "base/timer/timer.h"
#include "components/os_crypt/async/common/encryptor.h"
#include "base/no_destructor.h"
#include "base/rand_util.h"
#include "base/strings/string_util.h"
#include "build/build_config.h"
#if BUILDFLAG(IS_WIN)
#include "base/strings/utf_string_conversions.h"
#endif
#include "components/os_crypt/async/browser/key_provider.h"
#include "components/os_crypt/async/browser/os_crypt_async.h"
#include "components/os_crypt/async/common/algorithm.mojom.h"
#include "content/public/browser/browser_context.h"
#include "mojo/public/cpp/bindings/receiver_set.h"
#include "services/network/public/mojom/cookie_encryption_provider.mojom.h"
#include "services/network/public/cpp/transferable_directory.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "zebkit/engine/cookie_key_file.h"
#include "zebkit/engine/path_utf8.h"
#include "zebkit/engine/include/zebkit/zebkit.h"

#if defined(ZEBKIT_USE_DBUS)
#include "components/dbus/thread_linux/dbus_thread_linux.h"
#include "components/os_crypt/async/browser/freedesktop_secret_key_provider.h"
#endif

namespace zebkit {
namespace {
using KeyProvider = os_crypt_async::KeyProvider;
using KeyProviders = std::vector<std::pair<size_t, std::unique_ptr<KeyProvider>>>;

// zebkit_set_cookie_encryption_key()'s: the application's own key.
constexpr int kCookieStorageHostKey = 2;

struct HostCookieKey {
  std::optional<std::array<uint8_t, 32>> key;
  bool locked = false;
  // A zebkit_cookie_storage, or kCookieStorageHostKey.
  int mode = ZEBKIT_COOKIE_STORAGE_OS;
  std::string directory;
};
HostCookieKey& HostKey() {
  static base::NoDestructor<HostCookieKey> state;
  return *state;
}
class HostKeyProvider : public KeyProvider {
 public:
  explicit HostKeyProvider(const std::array<uint8_t, 32>& key) : key_(key) {}
  void GetKey(KeyCallback callback) override {
    std::move(callback).Run(
        "zbh", os_crypt_async::Encryptor::Key(
                   key_, os_crypt_async::mojom::Algorithm::kAES256GCM));
  }
  bool UseForEncryption() override { return true; }

 private:
  std::array<uint8_t, 32> key_;
};

class CookieCrypt : public network::mojom::CookieEncryptionProvider {
 public:
  explicit CookieCrypt(std::unique_ptr<os_crypt_async::KeyProvider> key)
      : crypt_(std::make_unique<os_crypt_async::OSCryptAsync>(Providers(std::move(key)))) {}
  bool Available() {
    if (state_ == State::kReady)
      return true;
    // OSCrypt caches failures. Replace it only once its single initialization
    // callback has completed and the previous Mojo requests have been served.
    if (state_ == State::kFailed) {
      if (HostKey().key)
        return false;
      auto key = CreateCookieKeyProvider();
      if (!key)
        return false;
      crypt_ = std::make_unique<os_crypt_async::OSCryptAsync>(Providers(std::move(key)));
      encryptor_.reset();
      state_ = State::kIdle;
    }
    Start();
    if (state_ != State::kLoading)
      return state_ == State::kReady;

    // Only one context can open at a time. A timeout detaches this waiter,
    // not the request. A later open can wait for that same request.
    base::RunLoop loop(base::RunLoop::Type::kNestableTasksAllowed);
    base::OneShotTimer timeout;
#if BUILDFLAG(IS_MAC)
    constexpr auto timeout_limit = base::Seconds(60);  // Keychain can prompt the user.
#else
    constexpr auto timeout_limit = base::Seconds(10);
#endif
    timeout.Start(FROM_HERE, timeout_limit, loop.QuitClosure());
    wake_ = loop.QuitClosure();
    loop.Run();
    wake_.Reset();
    return state_ == State::kReady;
  }

  void GetEncryptor(GetEncryptorCallback callback) override {
    Start();
    if (state_ == State::kLoading) {
      requests_.push_back(std::move(callback));
      return;
    }
    std::move(callback).Run(encryptor_);
  }

  auto Bind() {
    mojo::PendingRemote<network::mojom::CookieEncryptionProvider> remote;
    receivers_.Add(this, remote.InitWithNewPipeAndPassReceiver());
    return remote;
  }

 private:
  static KeyProviders Providers(std::unique_ptr<KeyProvider> key) {
    KeyProviders providers;
    providers.emplace_back(0, std::move(key));
    return providers;
  }
  // All callers share one GetInstance per provider. In particular, a retry
  // cannot overlap an old callback or invalidate its queued network requests.
  enum class State { kIdle, kLoading, kReady, kFailed };

  void Start() {
    if (state_ != State::kIdle)
      return;
    state_ = State::kLoading;
    // SharedCookieCrypt lives for the process. GetInstance may reply inline.
    crypt_->GetInstance(base::BindOnce(&CookieCrypt::Loaded, base::Unretained(this)));
  }

  void Loaded(scoped_refptr<os_crypt_async::Encryptor> encryptor) {
    encryptor_ = std::move(encryptor);
    while (!requests_.empty()) {
      auto callbacks = std::exchange(requests_, {});
      for (auto& callback : callbacks)
        std::move(callback).Run(encryptor_);
    }
    state_ = encryptor_ && encryptor_->IsEncryptionAvailable() ? State::kReady : State::kFailed;
    if (wake_)
      std::move(wake_).Run();
  }

  State state_ = State::kIdle;
  scoped_refptr<os_crypt_async::Encryptor> encryptor_;
  std::vector<GetEncryptorCallback> requests_;
  base::OnceClosure wake_;
  std::unique_ptr<os_crypt_async::OSCryptAsync> crypt_;
  mojo::ReceiverSet<network::mojom::CookieEncryptionProvider> receivers_;
};

#if defined(ZEBKIT_USE_DBUS)
class DesktopKeyProvider : public os_crypt_async::KeyProvider {
 public:
  DesktopKeyProvider()
      : backend_(
            base::CommandLine::ForCurrentProcess()->GetSwitchValueASCII(
                "password-store"),
            "Zebkit " + base::CommandLine::ForCurrentProcess()
                            ->GetProgram().BaseName().value(),
            dbus_thread_linux::GetSharedSessionBus()) {}
  void GetKey(KeyCallback callback) override {
    backend_.GetKey(base::BindOnce(
        [](KeyCallback callback, const std::string& tag,
           base::expected<os_crypt_async::Encryptor::Key, KeyError> key) {
          // Do not persist authentication cookies under the well-known
          // "peanuts" fallback key when the desktop keyring is unavailable.
          if (tag == "v10")
            key = base::unexpected(KeyError::kTemporarilyUnavailable);
          std::move(callback).Run(tag, std::move(key));
        },
        std::move(callback)));
  }
  bool UseForEncryption() override { return true; }

 private:
  os_crypt_async::FreedesktopSecretKeyProvider backend_;
};
#endif
}  // namespace

#if !BUILDFLAG(IS_MAC) && !BUILDFLAG(IS_WIN)
std::unique_ptr<os_crypt_async::KeyProvider> CreateCookieKeyProvider() {
#if defined(ZEBKIT_USE_DBUS)
  return std::make_unique<DesktopKeyProvider>();
#else
  return nullptr;
#endif
}
#endif

// A path given on the command line, as the UTF-8 that
// zebkit_set_cookie_storage() takes. On POSIX it is the OS's own bytes:
// FilePath::AsUTF8Unsafe() converts through the process's locale there, and
// before anything calls setlocale() that is "C", in which a name such as
// "密钥" is not valid and comes back empty.
static std::string PathArgument(const base::FilePath& path) {
#if BUILDFLAG(IS_WIN)
  return path.AsUTF8Unsafe();
#else
  return path.value();
#endif
}

void LockCookieStorage() {
  HostKey().locked = true;
}

bool PrepareCookieStorage(const std::vector<std::string>& args) {
  auto& state = HostKey();
  if (state.locked)
    return false;
  // A start refused here leaves the settings as they were, for another try.
  const HostCookieKey before = state;
  auto fail = [&state, &before] {
    state = before;
    return false;
  };
#if BUILDFLAG(IS_WIN)
  base::CommandLine::StringVector wide_args;
  for (const std::string& arg : args)
    wide_args.push_back(ArgumentToWide(arg));
  base::CommandLine command(wide_args);
#else
  base::CommandLine command(args);
#endif
  if (command.HasSwitch("zebkit-cookie-storage")) {
    std::string mode = command.GetSwitchValueASCII("zebkit-cookie-storage");
    if (mode != "os" && mode != "file") {
      fprintf(stderr, "zebkit: unknown cookie storage mode\n");
      return fail();
    }
    std::string directory =
        command.HasSwitch("zebkit-cookie-key-directory")
            ? PathArgument(
                  command.GetSwitchValuePath("zebkit-cookie-key-directory"))
            : (mode == "file" ? state.directory : std::string());
    if (!zebkit_set_cookie_storage(
            mode == "file" ? ZEBKIT_COOKIE_STORAGE_FILE
                           : ZEBKIT_COOKIE_STORAGE_OS,
            directory.empty() ? nullptr : directory.c_str())) {
      fprintf(stderr, "zebkit: invalid cookie storage configuration\n");
      return fail();
    }
  } else if (command.HasSwitch("zebkit-cookie-key-directory")) {
    std::string directory = PathArgument(
        command.GetSwitchValuePath("zebkit-cookie-key-directory"));
    if (state.mode != ZEBKIT_COOKIE_STORAGE_FILE ||
        !zebkit_set_cookie_storage(ZEBKIT_COOKIE_STORAGE_FILE,
                                   directory.c_str())) {
      fprintf(stderr, "zebkit: key directory requires file cookie storage\n");
      return fail();
    }
  }
  if (state.mode != ZEBKIT_COOKIE_STORAGE_FILE)
    return true;
  auto profile = command.GetSwitchValuePath("user-data-dir");
  if (profile.empty()) {
    fprintf(stderr,
            "zebkit: file cookie storage requires a profile directory\n");
    return fail();
  }
  std::error_code ec;
  auto path = std::filesystem::absolute(
      std::filesystem::u8path(PathArgument(profile)), ec);
  cookie_keys::Key key;
  std::string error;
  bool loaded =
      !ec && cookie_keys::LoadOrCreate(
                 path, std::filesystem::u8path(state.directory),
                 [](std::span<uint8_t> bytes) {
                   base::RandBytes(base::span(bytes.data(), bytes.size()));
                   return true;
                 },
                 key, error);
  if (!loaded) {
    fprintf(stderr, "zebkit: cookie file storage unavailable: %s\n",
            error.c_str());
    return fail();
  }
  state.key = key;
  return true;
}

namespace {
CookieCrypt* SharedCookieCrypt() {
  if (!HostKey().locked)
    return nullptr;
  static base::NoDestructor<std::unique_ptr<CookieCrypt>> crypt([] {
    std::unique_ptr<KeyProvider> key;
    if (HostKey().key)
      key = std::make_unique<HostKeyProvider>(*HostKey().key);
    else
      key = CreateCookieKeyProvider();
    return key ? std::make_unique<CookieCrypt>(std::move(key)) : nullptr;
  }());
  return crypt->get();
}
}  // namespace

bool PersistentCookiesAvailable() {
  auto* crypt = SharedCookieCrypt();
  return crypt && crypt->Available();
}

void ConfigurePersistentCookies(content::BrowserContext* context,
                                bool in_memory,
                                const base::FilePath& partition,
                                network::mojom::NetworkContextParams* params) {
  if (in_memory || context->IsOffTheRecord() || context->GetPath().empty())
    return;
  CookieCrypt* crypt = SharedCookieCrypt();
  if (!crypt) {
    LOG(ERROR) << "No OS cookie key provider; cookies remain in memory";
    return;
  }
  if (!params->file_paths)
    params->file_paths = network::mojom::NetworkContextFilePaths::New();
  params->file_paths->data_directory = network::TransferableDirectory(
      context->GetPath().Append(partition).AppendASCII("Network"));
  params->file_paths->cookie_database_name =
      base::FilePath(HostKey().key ? FILE_PATH_LITERAL("Cookies.host")
                                   : FILE_PATH_LITERAL("Cookies"));
  params->enable_encrypted_cookies = true;
  params->cookie_encryption_provider = crypt->Bind();
  // Keep Chromium's session-cookie lifetime semantics. Persistent cookies
  // survive restart; cookies without an expiry remain scoped to this run.
}
}  // namespace zebkit

extern "C" bool zebkit_set_cookie_encryption_key(const uint8_t* key,
                                                 size_t size) {
  auto& state = zebkit::HostKey();
  if (state.locked || (key ? size != 32 : size != 0))
    return false;
  if (key) {
    std::array<uint8_t, 32> copy;
    std::copy_n(key, copy.size(), copy.begin());
    state.key = copy;
    state.mode = zebkit::kCookieStorageHostKey;
    state.directory.clear();
  } else {
    state.key.reset();
    state.mode = ZEBKIT_COOKIE_STORAGE_OS;
    state.directory.clear();
  }
  return true;
}

extern "C" bool zebkit_set_cookie_storage(zebkit_cookie_storage storage,
                                          const char* key_directory) {
  auto& state = zebkit::HostKey();
  if (state.locked || (storage != ZEBKIT_COOKIE_STORAGE_OS &&
                       storage != ZEBKIT_COOKIE_STORAGE_FILE))
    return false;
  std::string directory = key_directory ? key_directory : "";
  if ((!directory.empty() && storage == ZEBKIT_COOKIE_STORAGE_OS) ||
      !base::IsStringUTF8(directory))
    return false;
  if (!directory.empty() && !std::filesystem::u8path(directory).is_absolute())
    return false;
  state.mode = storage;
  state.directory = std::move(directory);
  state.key.reset();
  return true;
}
