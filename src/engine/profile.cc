// Copyright 2013 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "zebkit/engine/profile.h"
#include "zebkit/engine/file_system_access.h"
#include "zebkit/engine/notifications.h"

#if BUILDFLAG(IS_WIN)
#include <windows.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include "base/files/scoped_file.h"
#include "base/posix/eintr_wrapper.h"
#include <sys/stat.h>
#include <unistd.h>
#if BUILDFLAG(IS_MAC)
#include <stdio.h>
#else
#include <sys/syscall.h>
#include <linux/fs.h>
#endif
#endif

#include <algorithm>
#include <set>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include "base/command_line.h"
#include "base/run_loop.h"
#include "base/uuid.h"
#include "base/json/json_reader.h"
#include "zebkit/engine/cookies.h"
#include "base/environment.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/no_destructor.h"
#include "base/task/thread_pool.h"
#include "base/path_service.h"
#include "base/logging.h"
#include "base/threading/scoped_blocking_call.h"
#include "base/threading/platform_thread.h"
#include "base/threading/thread_restrictions.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "components/keyed_service/content/browser_context_dependency_manager.h"
#include "components/keyed_service/core/simple_dependency_manager.h"
#include "components/keyed_service/core/simple_factory_key.h"
#include "components/keyed_service/core/simple_key_map.h"
#include "components/network_session_configurator/common/network_switches.h"
#include "components/origin_trials/browser/leveldb_persistence_provider.h"
#include "components/origin_trials/browser/origin_trials.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/origin_trials_controller_delegate.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/common/content_switches.h"
#include "zebkit/engine/content_index_provider.h"
#include "zebkit/engine/download_manager.h"
#include "zebkit/engine/permission_manager.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/background_sync_controller.h"
#include "zebkit/engine/accept_language_delegate.h"
#include "third_party/blink/public/common/origin_trials/trial_token_validator.h"

namespace zebkit {

using namespace content;

namespace {
std::set<base::FilePath>& OpenDirectories() {
  static base::NoDestructor<std::set<base::FilePath>> paths;
  return *paths;
}
}  // namespace

Profile::Profile(bool off_the_record, base::FilePath path, base::File directory_lock)
    : directory_lock_(std::move(directory_lock)),
      off_the_record_(off_the_record), path_(std::move(path)) {
  // As Chrome's Profile: a context closed before may have had this address, which
  // the dependency manager remembers as dead.
  BrowserContextDependencyManager::GetInstance()->MarkBrowserContextLive(this);
  if (path_.empty())
    CHECK(base::PathService::Get(kUserDataPath, &path_));
  key_ = std::make_unique<SimpleFactoryKey>(path_, off_the_record_);
  SimpleDependencyManager::GetInstance()->MarkContextLive(key_.get());
  SimpleKeyMap::GetInstance()->Associate(this, key_.get());
#if BUILDFLAG(IS_WIN)
  base::SetExtraNoExecuteAllowedPath(kUserDataPath);
#endif  // BUILDFLAG(IS_WIN)
  BrowserContextDependencyManager::GetInstance()->CreateBrowserContextServices(this);
}

Profile::~Profile() {
  NotifyWillBeDestroyed();

  // The SimpleDependencyManager should always be passed after the
  // BrowserContextDependencyManager. This is because the KeyedService instances
  // in the BrowserContextDependencyManager's dependency graph can depend on the
  // ones in the SimpleDependencyManager's graph.
  DependencyManager::PerformInterlockedTwoPhaseShutdown(
      BrowserContextDependencyManager::GetInstance(), this,
      SimpleDependencyManager::GetInstance(), key_.get());

  SimpleKeyMap::GetInstance()->Dissociate(this);

  ShutdownStoragePartitions();
  if (directory_lock_.IsValid())
    OpenDirectories().erase(path_);
}

std::unique_ptr<ZoomLevelDelegate> Profile::CreateZoomLevelDelegate(
    const base::FilePath&) {
  return nullptr;
}

base::FilePath Profile::GetPath() const {
  return path_;
}

bool Profile::IsOffTheRecord() {
  return off_the_record_;
}

DownloadManagerDelegate* Profile::GetDownloadManagerDelegate()  {
  if (!download_manager_delegate_.get()) {
    download_manager_delegate_ =
        std::make_unique<EngineDownloadManagerDelegate>();
    download_manager_delegate_->SetDownloadManager(GetDownloadManager());
  }

  return download_manager_delegate_.get();
}

BrowserPluginGuestManager* Profile::GetGuestManager() {
  return nullptr;
}

storage::SpecialStoragePolicy* Profile::GetSpecialStoragePolicy() {
  return nullptr;
}

PlatformNotificationService*
Profile::GetPlatformNotificationService() {
  // Web notifications, once permitted (notifications.h).
  if (!notifications_)
    notifications_ = std::make_unique<NotificationService>(this);
  return notifications_.get();
}

// What File System Access handles may do (file_system_access.h).
content::FileSystemAccessPermissionContext* Profile::GetFileSystemAccessPermissionContext() {
  if (!file_system_access_)
    file_system_access_ = std::make_unique<FileSystemAccessContext>();
  return file_system_access_.get();
}

PushMessagingService* Profile::GetPushMessagingService() {
  return nullptr;
}

StorageNotificationService*
Profile::GetStorageNotificationService() {
  return nullptr;
}

SSLHostStateDelegate* Profile::GetSSLHostStateDelegate() {
  return nullptr;
}

PermissionControllerDelegate*
Profile::GetPermissionControllerDelegate() {
  if (!permission_manager_.get())
    permission_manager_ = std::make_unique<PermissionManager>();
  return permission_manager_.get();
}

ClientHintsControllerDelegate*
Profile::GetClientHintsControllerDelegate() {
  return client_hints_controller_delegate_;
}

BackgroundFetchDelegate* Profile::GetBackgroundFetchDelegate() {
  return nullptr;
}

BackgroundSyncController* Profile::GetBackgroundSyncController() {
  if (!background_sync_controller_) {
    background_sync_controller_ =
        std::make_unique<BackgroundSyncControllerImpl>();
  }
  return background_sync_controller_.get();
}

BrowsingDataRemoverDelegate*
Profile::GetBrowsingDataRemoverDelegate() {
  return nullptr;
}

ContentIndexProvider* Profile::GetContentIndexProvider() {
  if (!content_index_provider_)
    content_index_provider_ = std::make_unique<ContentIndexProviderImpl>();
  return content_index_provider_.get();
}

ReduceAcceptLanguageControllerDelegate*
Profile::GetReduceAcceptLanguageControllerDelegate() {
  if (!reduce_accept_lang_controller_delegate_) {
    reduce_accept_lang_controller_delegate_ =
        std::make_unique<AcceptLanguageDelegate>(
            AcceptLanguages());
  }
  return reduce_accept_lang_controller_delegate_.get();
}

OriginTrialsControllerDelegate*
Profile::GetOriginTrialsControllerDelegate() {
  if (IsOffTheRecord())
    return nullptr;  // No persistent origin trials in a private context.
  if (!origin_trials_controller_delegate_) {
    origin_trials_controller_delegate_ =
        std::make_unique<origin_trials::OriginTrials>(
            std::make_unique<origin_trials::LevelDbPersistenceProvider>(
                GetPath(),
                GetDefaultStoragePartition()->GetProtoDatabaseProvider()),
            std::make_unique<blink::TrialTokenValidator>());
  }
  return origin_trials_controller_delegate_.get();
}

}  // namespace zebkit

namespace zebkit {

namespace {

// The private directory made when there was no home to give one.
base::FilePath& TemporaryUserData() {
  static base::NoDestructor<base::FilePath> path;
  return *path;
}

bool ValidContextName(const std::string& name) {
  if (name.empty() || name.size() > 64 ||
      name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
    return false;
  if (name == "con" || name == "aux" || name == "prn" || name == "nul")
    return false;
  return !(name.size() == 4 && (name.starts_with("com") || name.starts_with("lpt")) &&
           name[3] >= '1' && name[3] <= '9');
}

bool IsContextLink(const base::FilePath& path) {
#if BUILDFLAG(IS_WIN)
  const DWORD attrs = ::GetFileAttributesW(path.value().c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  return base::IsLink(path);
#endif
}

// Publish only a fully initialized directory. Another process either sees
// the complete marker or loses the no-replace rename and reports busy.
bool PublishDirectory(const base::FilePath& from, const base::FilePath& to) {
#if BUILDFLAG(IS_WIN)
  return ::MoveFileW(from.value().c_str(), to.value().c_str());
#else
#if BUILDFLAG(IS_MAC)
  if (renamex_np(from.value().c_str(), to.value().c_str(), RENAME_EXCL) == 0)
    return true;
#elif defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
  if (syscall(SYS_renameat2, AT_FDCWD, from.value().c_str(), AT_FDCWD,
              to.value().c_str(), RENAME_NOREPLACE) == 0)
    return true;
#else
  errno = ENOSYS;
#endif
  if (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP && errno != EPERM)
    return false;
  // Serialize legacy publishers within the private Contexts root. Plain
  // rename can replace an empty directory, so reject even a dangling link.
  base::ScopedFD parent(open(to.DirName().value().c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  // Different names share this brief publication lock. Only the per-account
  // marker lock is nonblocking and reports a busy context.
  if (!parent.is_valid() || HANDLE_EINTR(flock(parent.get(), LOCK_EX)) != 0)
    return false;
  struct stat st;
  if (lstat(to.value().c_str(), &st) == 0 || errno != ENOENT)
    return false;
  return rename(from.value().c_str(), to.value().c_str()) == 0;
#endif
}

struct DirectoryResult {
  base::File lock;
  std::string error;
};

DirectoryResult OpenMarker(const base::FilePath& marker, bool created) {
  auto fail = [](const char* why) { return DirectoryResult{base::File(), why}; };
  constexpr const char* busy = "busy: context directory is in use";
#if BUILDFLAG(IS_WIN)
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &sd, nullptr))
    return fail("unavailable: cannot prepare private directory permissions");
  base::ScopedClosureRunner free_sd(base::BindOnce([](void* ptr) { LocalFree(ptr); }, sd));
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), sd, FALSE};
  HANDLE handle = CreateFileW(marker.value().c_str(), GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes,
      created ? CREATE_NEW : OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return fail("unavailable: cannot open context marker");
  base::File lock(handle);
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(handle, &info) || info.nNumberOfLinks != 1 ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
    return fail("invalid: unsafe context ownership marker");
  OVERLAPPED offset = {};
  if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                  0, MAXDWORD, MAXDWORD, &offset))
    return fail(GetLastError() == ERROR_LOCK_VIOLATION ? busy : "unavailable: file lock failed");
#else
  const int fd = open(marker.value().c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC |
                      O_NONBLOCK | (created ? O_CREAT | O_EXCL : 0), 0600);
  if (fd < 0)
    return fail("unavailable: cannot open context marker");
  base::File lock(fd);
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid())
    return fail("invalid: unsafe context ownership marker");
  // fcntl record locks would disappear if any other fd for this inode closed.
  if (flock(fd, LOCK_EX | LOCK_NB) != 0)
    return fail(errno == EWOULDBLOCK ? busy : "unavailable: file lock failed");
#endif
  return {std::move(lock), {}};
}

// Never recurse into staging directories or reclaim a live writer. Limit
// cleanup to old UUIDs generated by this protocol, on new account creation.
void CleanStagingDirectories(const base::FilePath& parent) {
  const auto cutoff = base::Time::Now() - base::Days(1);
  base::FileEnumerator entries(parent, false, base::FileEnumerator::DIRECTORIES,
                               FILE_PATH_LITERAL(".new-*"));
  for (auto dir = entries.Next(); !dir.empty(); dir = entries.Next()) {
    const auto name = dir.BaseName().MaybeAsASCII();
    if (!name.starts_with(".new-") ||
        !base::Uuid::ParseLowercase(name.substr(5)).is_valid() ||
        entries.GetInfo().GetLastModifiedTime() >= cutoff || IsContextLink(dir))
      continue;
    const auto marker = dir.AppendASCII(".zebkit-context-v1");
    base::FileEnumerator files(dir, false, base::FileEnumerator::NAMES_ONLY);
    const auto first = files.Next();
    if (!first.empty()) {
      if (first != marker || !files.Next().empty())
        continue;
      auto held = OpenMarker(marker, false);
      if (!held.lock.IsValid())
        continue;
      const auto length = held.lock.GetLength();
      constexpr std::string_view prefix = "zebkit-context-v1:";
      if (length != 0) {
        if (length < 0 || length > static_cast<int64_t>(prefix.size() + 64))
          continue;
        std::string data(length, ' ');
        if (!held.lock.ReadAndCheck(0, base::as_writable_byte_span(data)) ||
            !data.starts_with(prefix) || !ValidContextName(data.substr(prefix.size())))
          continue;
      }
      base::DeleteFile(marker);
    }
    // Only empty directories can be removed.
    base::DeleteFile(dir);
  }
}

DirectoryResult PrepareDirectory(base::FilePath path, std::string name) {
  const auto parent = path.DirName();
  auto fail = [](const char* why) { return DirectoryResult{base::File(), why}; };
  constexpr const char* busy = "busy: context directory is in use";
#if BUILDFLAG(IS_WIN)
  // The network and storage sandboxes need inherited access. Only the
  // browser-owned marker receives a protected DACL.
  auto make = [](const base::FilePath& dir) {
    return !!CreateDirectoryW(dir.value().c_str(), nullptr);
  };
#else
  auto make = [](const base::FilePath& dir) {
    return mkdir(dir.value().c_str(), 0700) == 0;
  };
#endif
  if ((!make(parent) && !base::DirectoryExists(parent)) || IsContextLink(parent))
    return fail("unavailable: invalid or inaccessible Contexts directory");
  if (IsContextLink(path))
    return fail("invalid: context directory must not be a link");
  const bool created = !base::PathExists(path);
  auto dir = path;
  if (created) {
    CleanStagingDirectories(parent);
    dir = parent.AppendASCII(".new-" + base::Uuid::GenerateRandomV4().AsLowercaseString());
    if (!make(dir))
      return fail("unavailable: cannot create private context directory");
  }
  const auto marker = dir.AppendASCII(".zebkit-context-v1");
  base::ScopedClosureRunner rollback;
  if (created) {
    rollback.ReplaceClosure(base::BindOnce([](base::FilePath file) {
      base::DeleteFile(file);
      base::DeleteFile(file.DirName());
    }, marker));
  }
  if (!base::DirectoryExists(dir) || IsContextLink(dir) || IsContextLink(marker))
    return fail("invalid: unsafe context directory or ownership marker");
  if (!created && !base::PathExists(marker))
    return fail("invalid: directory is not owned by zebkit");
  auto result = OpenMarker(marker, created);
  if (!result.lock.IsValid())
    return result;
  const std::string identity = "zebkit-context-v1:" + name;
  if (created) {
    if (!result.lock.WriteAtCurrentPosAndCheck(base::as_byte_span(identity)) ||
        !result.lock.Flush())
      return fail("unavailable: cannot initialize context marker");
#if BUILDFLAG(IS_WIN)
    // An open descendant can prevent renaming its parent on Windows.
    result.lock.Close();
#endif
    if (!PublishDirectory(dir, path))
      return fail(base::PathExists(path) ? busy : "unavailable: cannot publish context directory");
    (void)rollback.Release();
#if BUILDFLAG(IS_WIN)
    if (IsContextLink(parent) || IsContextLink(path) || !base::DirectoryExists(path))
      return fail("invalid: unsafe published context directory");
    result = OpenMarker(path.AppendASCII(".zebkit-context-v1"), false);
    if (!result.lock.IsValid())
      return result;
#else
    return result;
#endif
  }
  std::string actual(identity.size(), ' ');
  if (result.lock.GetLength() != static_cast<int64_t>(actual.size()) ||
      !result.lock.ReadAndCheck(0, base::as_writable_byte_span(actual)) || actual != identity)
    return fail("invalid: incorrect context ownership marker");
  return result;
}

}  // namespace

std::unique_ptr<Profile> Profile::OpenContext(const char* options, std::string* error) {
  auto fail = [error](const char* message) -> std::unique_ptr<Profile> {
    *error = message;
    return nullptr;
  };
  if (!options)
    return std::make_unique<Profile>(true);
  auto parsed = base::JSONReader::Read(options, base::JSON_PARSE_RFC);
  if (!parsed || !parsed->is_dict())
    return fail("invalid: context options must be a JSON object");
  const auto& root = parsed->GetDict();
  if (root.empty())
    return std::make_unique<Profile>(true);
  const auto* storage = root.FindDict("storage");
  if (!storage || root.size() != 1)
    return fail("invalid: expected only a storage object in context options");
  const auto* mode = storage->FindString("mode");
  const auto* name = storage->FindString("name");
  if (storage->size() != static_cast<size_t>(mode != nullptr) + static_cast<size_t>(name != nullptr))
    return fail("invalid: storage accepts only string mode and name options");
  if (!mode || *mode == "memory") {
    if (name)
      return fail("invalid: storage.name requires persistent mode");
    return std::make_unique<Profile>(true);
  }
  if (*mode != "persistent")
    return fail("invalid: storage.mode must be memory or persistent");
  if (!name || !ValidContextName(*name))
    return fail("invalid: invalid or missing persistent storage.name");
  if (!TemporaryUserData().empty())
    return fail("unavailable: persistent contexts require a permanent user-data-dir");
  base::FilePath data;
  if (!base::PathService::Get(kUserDataPath, &data))
    return fail("unavailable: no user-data-dir");
  const auto path = data.AppendASCII("Contexts").AppendASCII(*name);
  if (!OpenDirectories().insert(path).second)
    return fail("busy: context directory is in use");
  // The reply retains the reservation if the nested loop exits early.
  auto undo = std::make_shared<base::ScopedClosureRunner>(base::BindOnce([](base::FilePath p) {
    OpenDirectories().erase(p);
  }, path));
  const bool cookies_available = PersistentCookiesAvailable();
  // The keychain wait can dispatch zebkit_quit(). Do not create a directory
  // for a context the caller will never receive.
  if (ContextShutdownRequested())
    return fail("unavailable: engine is shutting down");
  if (!cookies_available)
    return fail("unavailable: persistent cookie encryption is unavailable");
  auto result = std::make_shared<DirectoryResult>();
  base::RunLoop loop(base::RunLoop::Type::kNestableTasksAllowed);
  if (!base::ThreadPool::PostTaskAndReplyWithResult(
          FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_BLOCKING},
          base::BindOnce(&PrepareDirectory, path, *name),
          base::BindOnce([](std::shared_ptr<base::ScopedClosureRunner>,
                            std::shared_ptr<DirectoryResult> out, base::OnceClosure quit,
                            DirectoryResult value) {
            *out = std::move(value);
            std::move(quit).Run();
          }, undo, result, loop.QuitClosure())))
    return fail("unavailable: cannot schedule context initialization");
  loop.Run();
  if (!result->lock.IsValid()) {
    *error = result->error.empty() ? "unavailable: context initialization interrupted" : result->error;
    return nullptr;
  }
  (void)undo->Release();
  return std::make_unique<Profile>(false, path, std::move(result->lock));
}

bool PrepareUserDataDirectory(std::vector<std::string>* args, std::string* error) {
  // The last --user-data-dir before "--" is the one Chromium takes.
  const std::string prefix = std::string("--") + kUserDataDirSwitch + "=";
  std::string given;
  bool found = false;
  for (const std::string& arg : *args) {
    if (arg == "--")
      break;
    if (arg.starts_with(prefix)) {
      given = arg.substr(prefix.size());
      found = true;
    }
  }
  if (found && !given.empty()) {
    const base::FilePath path = PathFromUTF8(given);
    if (!base::DirectoryExists(path) && !base::CreateDirectory(path)) {
      *error = "The profile directory could not be created: " + given;
      return false;
    }
    return true;
  }
  // No home to find one in: for a run of its own, not kept. A new directory
  // only the user can read, not a fixed name another user could make first.
  base::FilePath path;
  if (!base::CreateNewTempDirectory(FILE_PATH_LITERAL("zebkit-profile-"), &path)) {
    *error = "No profile directory was given and none could be made";
    return false;
  }
  TemporaryUserData() = path;
  auto at = std::find(args->begin(), args->end(), "--");
  args->insert(at, prefix + PathToUTF8(path));
  return true;
}

void DeleteTemporaryUserData() {
  if (TemporaryUserData().empty())
    return;
  const base::FilePath path = TemporaryUserData();
  TemporaryUserData().clear();
  // Best effort, on the calling thread: the thread pool has stopped. A child
  // process still exiting may hold a file a little longer (on Windows that
  // refuses the delete), so a few more tries, a second in all.
  base::ScopedAllowBlockingForTesting allow_blocking;
  for (int attempt = 0; !base::DeletePathRecursively(path) && attempt < 10; ++attempt)
    base::PlatformThread::Sleep(base::Milliseconds(100));
}

void RegisterUserDataPath() {
  base::PathService::RegisterProvider(
      [](int key, base::FilePath* result) {
        if (key != kUserDataPath)
          return false;
        const base::CommandLine& command = *base::CommandLine::ForCurrentProcess();
        // --user-data-dir, which EngineArguments() always gives when it can.
        base::FilePath path = command.GetSwitchValuePath(kUserDataDirSwitch);
        if (!path.empty()) {
          if (base::DirectoryExists(path) || base::CreateDirectory(path)) {
            if (!path.IsAbsolute())
              path = base::MakeAbsoluteFilePath(path);
            if (!path.empty()) {
              *result = path;
              return true;
            }
          }
        }
        // PrepareUserDataDirectory() gave one, or the engine does not start.
        LOG(ERROR) << "The profile directory could not be made: " << path.value();
        return false;
      },
      kUserDataPath, kUserDataPath + 1);
}

}  // namespace zebkit
