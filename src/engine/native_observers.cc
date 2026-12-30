#include "zebkit/engine/native_observers.h"

#include <algorithm>
#include <cstring>
#include <string_view>

#include "base/containers/adapters.h"
#include "base/json/json_writer.h"
#include "base/native_library.h"
#include "base/strings/string_util.h"
#include "build/build_config.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/hook_log.h"
#include "zebkit/engine/include/zebkit/plugin.h"

namespace zebkit {
namespace {

bool ValidName(zkp_bytes bytes) {
  if (!bytes.data || !bytes.len || bytes.len > 128)
    return false;
  std::string_view name(bytes.data, bytes.len);
  return !name.contains('\0') && base::IsStringUTF8(name);
}

}  // namespace

struct NativeObservers::Entry {
  explicit Entry(const zkp_plugin_v1* api)
      : plugin(api), name(api->id.data, api->id.len) {}

  static zkp_status ZKP_CALL Subscribe(void* context, zkp_event_fn callback) {
    if (!context || !callback)
      return ZKP_INVALID;
    if (!CurrentlyOnEngineThread())
      return ZKP_WRONG_STATE;
    auto& self = *static_cast<Entry*>(context);
    if (!self.starting || self.event)
      return ZKP_WRONG_STATE;
    self.event = callback;
    return ZKP_OK;
  }

  static zkp_status ZKP_CALL Query(void* context, uint32_t kind, uint32_t major,
                                   uint32_t minor, const void** out) {
    if (!out)
      return ZKP_INVALID;
    *out = nullptr;
    if (!context)
      return ZKP_INVALID;
    if (!CurrentlyOnEngineThread() || !static_cast<Entry*>(context)->starting)
      return ZKP_WRONG_STATE;
    if (kind != ZKP_DIAGNOSTICS)
      return ZKP_UNSUPPORTED;
    static const zkp_diagnostics_v1 api = {ZKP_V1(zkp_diagnostics_v1, ZKP_DIAGNOSTICS),
                                            Subscribe};
    if (major != api.h.major || minor > api.h.minor)
      return ZKP_INCOMPATIBLE;
    *out = &api;
    return ZKP_OK;
  }

  static zkp_status ZKP_CALL Log(void* context, zkp_bytes topic, zkp_bytes message) {
    if (!context || (message.len && !message.data))
      return ZKP_INVALID;
    if (!CurrentlyOnEngineThread())
      return ZKP_WRONG_STATE;
    if (!ValidName(topic) || message.len > 65536)
      return ZKP_INVALID;
    std::string text(message.data ? message.data : "", message.len);
    if (!base::IsStringUTF8(text))
      return ZKP_INVALID;
    HookLog(std::string(topic.data, topic.len),
            base::WriteJson(base::Value(std::move(text))).value_or("null"),
            static_cast<Entry*>(context)->name);
    return ZKP_OK;
  }

  const zkp_plugin_v1* const plugin;
  const std::string name;
  const zkp_host_v1 host = {ZKP_V1(zkp_host_v1, ZKP_HOST), this, Query, Log};
  void* instance = nullptr;
  zkp_event_fn event = nullptr;
  bool starting = false;
  bool started = false;
};

NativeObservers::NativeObservers() = default;
NativeObservers::NativeObservers(NativeObservers&&) = default;
NativeObservers::~NativeObservers() = default;

bool NativeObservers::Load(const base::FilePath& path, std::string* error) {
#if BUILDFLAG(IS_LINUX) && defined(ARCH_CPU_X86_64) && !defined(ZEBKIT_WITHOUT_HOOK_TOOLS)
  if (!path.IsAbsolute() || path.ReferencesParent() || !path.MatchesExtension(".so")) {
    *error = "--hook-native requires an absolute path to a trusted .so";
    return false;
  }
  // Only explicit argv can reach this entry. Constructors run before query.
  // Keep the library resident for the process lifetime, even after shutdown.
  base::NativeLibraryLoadError failure;
  auto library = base::LoadNativeLibrary(path, &failure);
  if (!library) {
    *error = failure.ToString();
    return false;
  }
  auto query = reinterpret_cast<zkp_entry_v1>(
      base::GetFunctionPointerFromNativeLibrary(library, "zebkit_plugin_query_v1"));
  const auto* plugin = query ? query() : nullptr;
  if (!plugin || !zkp_has(&plugin->h, ZKP_PLUGIN, 1, 0, ZKP_END(zkp_plugin_v1, stop)) ||
      plugin->min_host_minor || plugin->reserved || !ValidName(plugin->id) ||
      !plugin->start || !plugin->stop) {
    *error = "incompatible native plugin: " + path.value();
    return false;
  }
  auto entry = std::make_unique<Entry>(plugin);
  if (std::ranges::any_of(entries_, [&](const auto& other) { return other->name == entry->name; })) {
    *error = "duplicate native plugin: " + entry->name;
    return false;
  }
  entries_.push_back(std::move(entry));
  return true;
#else
  *error = "native diagnostic plugins are unavailable on this target";
  return false;
#endif
}

bool NativeObservers::Start(std::string* error) {
  for (auto& item : entries_) {
    item->starting = true;
    auto status = item->plugin->start(&item->host, ZKP_LITERAL("{}"), &item->instance);
    item->starting = false;
    if (status != ZKP_OK) {
      *error = item->name + ": native start failed (" + std::to_string(status) + ")";
      Stop();
      return false;
    }
    item->started = true;
  }
  return true;
}

void NativeObservers::Report(const char* event, int pid, int id, int version) {
  for (auto& item : entries_) {
    if (!item->started || !item->event)
      continue;
    const zkp_status status =
        item->event(item->instance, zkp_slice(event, strlen(event)), pid, id, version);
    if (status != ZKP_OK) {
      item->event = nullptr;
      base::DictValue detail;
      detail.Set("status", status);
      detail.Set("event", event);
      HookLog("plugin.error", *base::WriteJson(detail), item->name);
    }
  }
}

void NativeObservers::Stop() {
  for (auto& item : base::Reversed(entries_)) {
    item->event = nullptr;
    if (item->started) {
      item->started = false;
      item->plugin->stop(item->instance);
    }
  }
}

}  // namespace zebkit
