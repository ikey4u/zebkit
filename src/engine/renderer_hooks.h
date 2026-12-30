#ifndef ZEBKIT_ENGINE_RENDERER_HOOKS_H_
#define ZEBKIT_ENGINE_RENDERER_HOOKS_H_

#include "services/service_manager/public/cpp/binder_registry.h"

namespace content {
class RenderFrame;
class RenderProcessHost;
}

namespace zebkit {
void RegisterHookHost(service_manager::BinderRegistry* registry, content::RenderProcessHost* process);
void StopRendererHooks();
void BroadcastHookVersion();
void StartRendererHooks();
void ObserveHookContexts(content::RenderFrame* frame);
void ObserveHookWorker();
}  // namespace zebkit
#endif
