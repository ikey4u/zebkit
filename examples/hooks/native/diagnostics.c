#define ZKP_IMPLEMENTATION
#include "zebkit/plugin.h"

static zkp_status ZKP_CALL report(void *instance, zkp_bytes event, int32_t pid,
                                   int32_t id, int32_t version) {
    const zkp_host_v1 *host = (const zkp_host_v1 *)instance;
    if (pid <= 0 || id < 0 || version <= 0) return ZKP_INVALID;
    return host->log(host->context, ZKP_LITERAL("native.event"), event);
}

static zkp_status ZKP_CALL start(const zkp_host_v1 *host, zkp_bytes config,
                                 void **instance) {
    (void)config;
    const zkp_diagnostics_v1 *events;
    zkp_status status = zkp_get_diagnostics(host, &events);
    if (status != ZKP_OK) return status;
    *instance = (void *)host;
    return events->subscribe(host->context, report);
}

static void ZKP_CALL stop(void *instance) {
    const zkp_host_v1 *host = (const zkp_host_v1 *)instance;
    host->log(host->context, ZKP_LITERAL("native.stop"), ZKP_LITERAL("stopped"));
}

ZKP_EXPORT const zkp_plugin_v1 *ZKP_CALL zebkit_plugin_query_v1(void) {
    static const zkp_plugin_v1 plugin = {
        ZKP_V1(zkp_plugin_v1, ZKP_PLUGIN), {"contexts", 8}, 0, 0, start, stop
    };
    return &plugin;
}
