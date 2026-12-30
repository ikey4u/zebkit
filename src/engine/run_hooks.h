#ifndef ZEBKIT_ENGINE_RUN_HOOKS_H_
#define ZEBKIT_ENGINE_RUN_HOOKS_H_

#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "zebkit/engine/startup_settings.h"
#include "zebkit/engine/include/zebkit/zebkit.h"

namespace zebkit {

inline constexpr unsigned kMaxRendererObservers = 8;

struct RendererObserver {
  std::string name;
  std::string source;
  bool workers;
};

const std::vector<RendererObserver>& RendererObservers();

struct BrowserPlugin {
  std::string name;
  std::string path;
  std::string source;
};

// Called only on the caller's original arguments, before settings or the
// environment can contribute any additional switches.
bool PrepareRunHooks(std::vector<std::string>* args, DefaultArgsPolicy* policy,
                     bool* replay, bool* integration, std::string* error);
bool ReadHookImport(const base::FilePath& path, base::FilePath* absolute, std::string* source);
std::string IdlCatalog();
int HookVersion();
bool UpdatingHooks();
int HookLogVersion();
void NativeEvent(const char* event, int pid, int id, int version);
bool StartRunHooks();
void RunHooksViewCreated(zebkit_view* view);
void StopRunHooks();
bool LoadBrowserPlugins(const std::vector<BrowserPlugin>& plugins, std::string* error);
void BrowserPluginsViewCreated(zebkit_view* view);
void UnloadBrowserPlugins();

}  // namespace zebkit
#endif
