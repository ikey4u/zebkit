#include "zebkit/engine/run_hooks.h"

#include <algorithm>
#include <future>
#include <memory>
#include <string_view>

#include "base/auto_reset.h"
#include "base/files/file_util.h"
#include "base/process/process_handle.h"
#include "base/task/thread_pool.h"
#include "zebkit/engine/c_api_util.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/include/zebkit/automation.h"
#include "base/json/json_reader.h"
#include "base/strings/string_util.h"
#include "zebkit/engine/hook_log.h"
#include "zebkit/engine/native_observers.h"
#include "zebkit/engine/renderer_hooks.h"
#ifndef ZEBKIT_WITHOUT_HOOK_TOOLS
#include "third_party/zlib/google/compression_utils.h"
#include "zebkit/engine/idl_catalog.h"
#endif
#include "zebkit/engine/path_utf8.h"

namespace zebkit {
namespace {
struct Options {
  std::vector<std::string> scripts;
  std::vector<base::FilePath> paths;
  std::vector<base::FilePath> preload_paths;
  std::vector<BrowserPlugin> plugins;
  std::vector<RendererObserver> observers;
  NativeObservers native;
  int version = 1;
  bool browser = false;
  bool updating = false;
  int registering = 0;
  bool replay = false;
};
Options* active = nullptr;

// Both the C entry point and V8's resolver are synchronous. Only file work
// runs on the pool. The caller waits for that task alone, never for a reply
// posted back to the UI sequence or for a nested message loop.
template <typename ReadFiles>
bool ReadOnWorker(ReadFiles read) {
  std::packaged_task<bool()> task(std::move(read));
  auto done = task.get_future();
  return base::ThreadPool::PostTask(
             FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::BLOCK_SHUTDOWN},
             base::BindOnce([](std::packaged_task<bool()> run) { run(); }, std::move(task))) &&
         done.get();
}

bool Read(const base::FilePath& path, std::string* content, std::string* error,
          bool binary = false) {
  if (!base::ReadFileToStringWithMaxSize(path, content, 16 * 1024 * 1024)) {
    *error = "cannot read " + PathToUTF8(path);
    return false;
  }
  if (!binary && (!base::IsStringUTF8(*content) || content->contains('\0'))) {
    *error = "expected UTF-8 without NUL in " + PathToUTF8(path);
    return false;
  }
  return true;
}

bool AddPlugin(base::FilePath path, Options& options, std::string* error) {
  if (base::DirectoryExists(path))
    path = path.AppendASCII("hook.json");
  std::string name = PathToUTF8(path.BaseName());
  if (path.MatchesExtension(FILE_PATH_LITERAL(".json"))) {
    std::string json;
    if (!Read(path, &json, error))
      return false;
    auto manifest = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
    const auto* browser = manifest ? manifest->FindString("browser") : nullptr;
    if (!manifest || (!browser && !manifest->contains("renderer")) ||
        (manifest->contains("browser") && (!browser || browser->empty() || browser->contains('\0')))) {
      *error = PathToUTF8(path) + ": expected a browser entry or renderer observer";
      return false;
    }
    if (const auto* id = manifest->FindString("name"))
      name = *id;
    if (manifest->contains("renderer")) {
      const auto* spec = manifest->FindDict("renderer");
      const auto* script = spec ? spec->FindString("script") : nullptr;
      const auto workers = spec ? spec->FindBool("includeWorkers") : std::nullopt;
      if (!script || script->contains('\0') || spec->size() != (workers ? 2u : 1u) ||
          options.observers.size() >= kMaxRendererObservers || name.empty() || name.size() > 128 || name.contains('\0')) {
        *error = PathToUTF8(path) + ": expected renderer.script and optional includeWorkers";
        return false;
      }
      auto relative = PathFromUTF8(*script);
      if (relative.IsAbsolute() || relative.ReferencesParent() ||
          !relative.MatchesExtension(FILE_PATH_LITERAL(".mjs"))) {
        *error = PathToUTF8(path) + ": expected a relative .mjs renderer module";
        return false;
      }
      std::string source;
      if (!Read(path.DirName().Append(relative), &source, error))
        return false;
      if (source.empty() || source.size() > 256 * 1024) {
        *error = PathToUTF8(path) + ": renderer module must be 1 to 262144 bytes";
        return false;
      }
      options.observers.push_back({name, std::move(source), workers.value_or(false)});
      if (!browser)
        return true;
    }
    auto relative = PathFromUTF8(*browser);
    if (relative.IsAbsolute() || relative.ReferencesParent()) {
      *error = PathToUTF8(path) + ": browser entry must be a relative path";
      return false;
    }
    path = path.DirName().Append(relative);
  }
  const bool wasm = path.MatchesExtension(FILE_PATH_LITERAL(".wasm"));
  if (!wasm && !path.MatchesExtension(FILE_PATH_LITERAL(".mjs"))) {
    *error = "unsupported browser plugin " + PathToUTF8(path);
    return false;
  }
  std::string bytes;
  if (!Read(path, &bytes, error, wasm))
    return false;
  options.plugins.push_back({name, PathToUTF8(base::MakeAbsoluteFilePath(path)), std::move(bytes)});
  return true;
}
}  // namespace

bool ReadHookImport(const base::FilePath& path, base::FilePath* absolute, std::string* source) {
  return ReadOnWorker([&] {
    *absolute = base::MakeAbsoluteFilePath(path);
    std::string error;
    return !absolute->empty() && Read(*absolute, source, &error);
  });
}

const std::vector<RendererObserver>& RendererObservers() {
  return active->observers;
}

std::string IdlCatalog() {
#ifdef ZEBKIT_WITHOUT_HOOK_TOOLS
  return {};
#else
  std::string json;
  CHECK(compression::GzipUncompress(base::span(kIdlCatalog), &json));
  return json;
#endif
}

bool PrepareRunHooks(std::vector<std::string>* args, DefaultArgsPolicy* policy,
                     bool* replay, bool* integration, std::string* error) {
  if (active) {
    *error = "browser hooks already configured";
    return false;
  }
  std::string settings, output, input;
  bool viewer = false, open = true;
  Options options;
  std::vector<base::FilePath> libraries;
  std::vector<std::string> keep;
  constexpr std::string_view prefix = "--zebkit-run-";
  for (auto& arg : *args) {
    if (!arg.starts_with(prefix) || keep.empty()) {
      keep.push_back(std::move(arg));
      continue;
    }
    const auto eq = arg.find('=');
    const auto key = arg.substr(prefix.size(), eq - prefix.size());
    const auto value = eq == std::string::npos ? std::string() : arg.substr(eq + 1);
    const std::string option = "--" + arg.substr(prefix.size());
    if (key == "hook-idl-all") {
      *error = "this build provides an IDL catalog only; runtime IDL interception is unavailable";
      return false;
    }
    if (key == "hook-ui" && (eq == std::string::npos || value == "no-open")) {
      viewer = true;
      open = value.empty();
    } else if (value.empty()) {
      *error = "invalid option " + option;
      return false;
    } else if (key == "settings" && settings.empty()) {
      settings = value;
    } else if (key == "hook-log" && output.empty()) {
      output = value;
    } else if (key == "hook-replay" && input.empty()) {
      input = value;
    } else if (key == "preload") {
      options.preload_paths.push_back(PathFromUTF8(value));
      if (!Read(options.preload_paths.back(), &options.scripts.emplace_back(), error))
        return false;
    } else if (key == "hook-native") {
      libraries.push_back(PathFromUTF8(value));
    } else if (key == "hook") {
      options.paths.push_back(PathFromUTF8(value));
      if (!AddPlugin(options.paths.back(), options, error))
        return false;
    } else {
      *error = "unknown or repeated option " + option;
      return false;
    }
  }
  *args = std::move(keep);
  if (!settings.empty()) {
    std::string json;
    if (!Read(PathFromUTF8(settings), &json, error))
      return false;
    if (!ApplyStartupSettings(json.c_str(), args, integration, policy, error)) {
      *error = settings + ": " + *error;
      return false;
    }
  }
  if (std::ranges::any_of(*args, [](std::string_view arg) {
        return arg == "--headless" || arg.starts_with("--headless=") ||
               arg == "--remote-debugging-pipe" || arg.starts_with("--playwright-port=");
      }))
    open = false;
  if (!input.empty()) {
    if (!libraries.empty() || !options.paths.empty() || !options.scripts.empty() || !output.empty()) {
      *error = "--hook-replay cannot be combined with live hooks, preloads or logging";
      return false;
    }
    options.replay = *replay = viewer = true;
    if (std::ranges::find(*args, "--headless") == args->end())
      args->push_back("--headless");
  }
  if (!options.observers.empty() && !viewer && output.empty()) {
    *error = "renderer observers require --hook-log or --hook-ui";
    return false;
  }
  if (!libraries.empty() && !viewer && output.empty()) {
    *error = "native observers require --hook-log or --hook-ui";
    return false;
  }
  if (!viewer && output.empty() && options.scripts.empty() && options.plugins.empty())
    return true;
  if (!PrepareHookLog(output, input, viewer, open, error))
    return false;
  for (const auto& path : libraries) {
    if (!options.native.Load(path, error)) {
      StopHookLog();
      return false;
    }
  }
  active = new Options(std::move(options));
  return true;
}

bool StartRunHooks() {
  if (!active)
    return true;
  if (!StartHookLog())
    return false;
  if (active->replay)
    return true;
  std::string error;
  auto plugins = std::move(active->plugins);
  active->browser = !plugins.empty();
  base::AutoReset updating(&active->updating, true);
  if (!active->native.Start(&error) ||
      (!plugins.empty() && !LoadBrowserPlugins(plugins, &error))) {
    fprintf(stderr, "zebkit: %s\n", error.c_str());
    return false;
  }
  HookLog("session.start", "{}");
  return true;
}

void RunHooksViewCreated(zebkit_view* view) {
  if (!active || active->replay)
    return;
  for (const auto& script : active->scripts)
    zebkit_view_add_script(view, script.c_str());
  HookLog("view.created", "{}");
  NativeEvent("view.created", static_cast<int>(base::GetCurrentProcId()), 0, HookVersion());
  BrowserPluginsViewCreated(view);
}

void NativeEvent(const char* event, int pid, int id, int version) {
  if (active)
    active->native.Report(event, pid, id, version);
}

int HookVersion() {
  return active ? active->version : 0;
}

bool UpdatingHooks() {
  return active && active->updating;
}

int HookLogVersion() {
  return active && active->registering ? active->registering : HookVersion();
}

int ReloadHooks(char** error) {
  if (error)
    *error = nullptr;
  if (!CurrentlyOnEngineThread() || !active || (active->paths.empty() && active->preload_paths.empty()) || active->updating) {
    SetError(error, "no active browser plugins or registration already in progress");
    return 0;
  }
  base::AutoReset updating(&active->updating, true);
  Options next;
  std::string reason;
  if (!ReadOnWorker([&next, &reason, paths = active->paths, preloads = active->preload_paths] {
        for (const auto& path : paths) {
          if (!AddPlugin(path, next, &reason))
            return false;
        }
        for (const auto& path : preloads) {
          if (!Read(path, &next.scripts.emplace_back(), &reason))
            return false;
        }
        return true;
      })) {
    SetError(error, reason.empty() ? "cannot schedule reload" : reason);
    return 0;
  }
  if ((!next.observers.empty() && !LiveHookLog()) ||
      (!next.plugins.empty()) != active->browser) {
    SetError(error, "changing browser runtime or enabling logging requires restart");
    return 0;
  }
  // Publish only after the entire browser batch succeeds.
  if (!next.plugins.empty()) {
    base::AutoReset registering(&active->registering, active->version + 1);
    if (!LoadBrowserPlugins(next.plugins, &reason)) {
      SetError(error, reason);
      return 0;
    }
  }
  ++active->version;
  active->observers = std::move(next.observers);
  active->scripts = std::move(next.scripts);
  BroadcastHookVersion();
  HookLog("session.reload", "{}");
  return active->version;
}

void StopRunHooks() {
  if (!active)
    return;
  active->updating = true;
  UnloadBrowserPlugins();
  active->native.Stop();
  StopHookLog();
  delete std::exchange(active, nullptr);
}
}  // namespace zebkit

int zebkit_hooks_reload(char** error) {
  return zebkit::ReloadHooks(error);
}
