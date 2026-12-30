#define ZKP_IMPLEMENTATION
#include "zebkit/plugin.h"
#include <string.h>
#include <stdlib.h>

typedef struct {
    const zkp_host_v1 *host;
    const zkp_compile_v1 *compile;
} demo;

static zkp_status ZKP_CALL rewrite(void *state, zkp_call *call, uint32_t format,
                                    zkp_bytes url, zkp_bytes input) {
    const demo *self = (const demo *)state;
    (void)url;
    if (format == ZKP_JS && input.len == 4 && !memcmp(input.data, "demo", 4)) {
        char output[] = "ok";
        zkp_status s = self->compile->replace(call, zkp_slice(output, sizeof(output)-1));
        memset(output, 0, sizeof(output));
        return s;
    }
    return ZKP_OK;
}
static zkp_status ZKP_CALL start(const zkp_host_v1 *host, zkp_bytes config,
                                  void **out) {
    const zkp_compile_v1 *api;
    zkp_status s = zkp_get_compile(host, &api);
    (void)config;
    if (s != ZKP_OK) return s;
    demo *self = (demo *)malloc(sizeof(*self));
    if (!self) return ZKP_FAILED;
    self->host = host;
    self->compile = api;
    s = api->subscribe(host->context, ZKP_JS, rewrite);
    if (s != ZKP_OK) { free(self); return s; }
    *out = self;
    return ZKP_OK;
}
static void ZKP_CALL stop(void *state) {
    demo *self = (demo *)state;
    const zkp_host_v1 *h = self->host;
    (void)h->log(h->context, ZKP_LITERAL("demo"), ZKP_LITERAL("stop"));
    free(self);
}
ZKP_EXPORT const zkp_plugin_v1 *ZKP_CALL zebkit_plugin_query_v1(void) {
    static const zkp_plugin_v1 plugin = {
        ZKP_V1(zkp_plugin_v1, ZKP_PLUGIN), {"demo.example", 12}, 0, 0, start, stop
    };
    return &plugin;
}
