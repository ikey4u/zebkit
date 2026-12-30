#ifndef ZEBKIT_ENGINE_HOOK_LOG_H_
#define ZEBKIT_ENGINE_HOOK_LOG_H_

#include <cstdint>
#include <string>

namespace zebkit {

// The session is created before the browser starts. The viewer and file sink
// own no view or automation endpoint.
bool PrepareHookLog(const std::string& output, const std::string& replay,
                    bool viewer, bool open, std::string* error);
bool StartHookLog();
bool LiveHookLog();
void HookConfigLog(int pid, int version, int loaded, int failed);
void HookContextLog(int pid, int version, const char* topic, int64_t id, bool worker);
void HookSampleLog(int pid, int version, const char* topic, int id, bool worker,
                   const std::string& name, int value, const std::string& error);
void StopHookLog();
void HookLog(std::string topic, std::string payload, std::string plugin = "zebkit");

}  // namespace zebkit
#endif
