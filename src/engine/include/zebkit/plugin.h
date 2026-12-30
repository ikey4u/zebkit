#ifndef ZEBKIT_PLUGIN_H
#define ZEBKIT_PLUGIN_H
/* Experimental plugin ABI, RFC 261230-01. No libzebkit link dependency. */
#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
# define ZKP_CALL __cdecl
# ifdef ZKP_IMPLEMENTATION
#  define ZKP_EXPORT __declspec(dllexport)
# else
#  define ZKP_EXPORT
# endif
#else
# define ZKP_CALL
# define ZKP_EXPORT __attribute__((visibility("default")))
#endif
#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t zkp_status;
#define ZKP_OK              0
#define ZKP_INVALID        -1
#define ZKP_INCOMPATIBLE   -2
#define ZKP_UNSUPPORTED    -3
#define ZKP_DENIED         -4
#define ZKP_WRONG_STATE    -5
#define ZKP_LIMIT          -6
#define ZKP_FAILED         -7

/* Frozen leaf types. Slices are borrowed, byte-counted, possibly binary. */
typedef struct { const char *data; size_t len; } zkp_bytes;
typedef struct { uint32_t size, major, minor, kind; } zkp_header;
#define ZKP_HOST     1u
#define ZKP_PLUGIN   2u
#define ZKP_COMPILE  3u
#define ZKP_MEMBER   4u
#define ZKP_VALUES   5u
#define ZKP_DIAGNOSTICS 6u
#define ZKP_V1(T,K) { (uint32_t)sizeof(T), 1u, 0u, (K) }
#define ZKP_END(T,F) (offsetof(T,F) + sizeof(((T *)0)->F))
static inline int zkp_has(const zkp_header *h, uint32_t kind,
                          uint32_t major, uint32_t minor, size_t end) {
    return h && h->size >= sizeof(*h) && h->size >= end &&
           h->kind == kind && h->major == major && h->minor >= minor;
}
static inline zkp_bytes zkp_slice(const char *p, size_t n) {
    zkp_bytes b = {p, n}; return b;
}
#define ZKP_LITERAL(S) zkp_slice("" S, sizeof(S)-1u)

typedef struct zkp_call zkp_call;
typedef struct zkp_host_v1 {
    zkp_header h;
    void *context;
    zkp_status (ZKP_CALL *query)(void *, uint32_t kind, uint32_t major,
                                 uint32_t min_minor, const void **out);
    /* UTF-8 topic (1..128 bytes) and plain UTF-8 text (up to 65536 bytes).
     * {NULL, 0} is an empty message. The JSONL payload is a string. */
    zkp_status (ZKP_CALL *log)(void *, zkp_bytes topic, zkp_bytes message);
} zkp_host_v1;

typedef struct zkp_plugin_v1 {
    zkp_header h;
    zkp_bytes id;
    uint32_t min_host_minor;
    uint32_t reserved;
    zkp_status (ZKP_CALL *start)(const zkp_host_v1 *, zkp_bytes config_json,
                                 void **instance);
    void (ZKP_CALL *stop)(void *instance);
} zkp_plugin_v1;
typedef const zkp_plugin_v1 *(ZKP_CALL *zkp_entry_v1)(void);
ZKP_EXPORT const zkp_plugin_v1 *ZKP_CALL zebkit_plugin_query_v1(void);

/* Browser process only. Subscribe during start. Event names are borrowed.
 * Context IDs are process-local. A view.created notification has no ID.
 * Non-OK disables further delivery to this instance until shutdown. */
typedef zkp_status (ZKP_CALL *zkp_event_fn)(void *instance, zkp_bytes event,
    int32_t pid, int32_t context_id, int32_t config_version);
typedef struct zkp_diagnostics_v1 {
    zkp_header h;
    zkp_status (ZKP_CALL *subscribe)(void *context, zkp_event_fn callback);
} zkp_diagnostics_v1;

/* The Browser host currently implements ZKP_DIAGNOSTICS only. */
static inline zkp_status zkp_get_diagnostics(const zkp_host_v1 *host,
                                             const zkp_diagnostics_v1 **out) {
    const void *raw = NULL;
    zkp_status status;
    if (!out) return ZKP_INVALID;
    *out = NULL;
    if (!host || !zkp_has(&host->h, ZKP_HOST, 1, 0, ZKP_END(zkp_host_v1, log))
        || !host->context || !host->query || !host->log) return ZKP_INCOMPATIBLE;
    status = host->query(host->context, ZKP_DIAGNOSTICS, 1, 0, &raw);
    if (status != ZKP_OK) return status;
    if (!zkp_has((const zkp_header *)raw, ZKP_DIAGNOSTICS, 1, 0,
                 ZKP_END(zkp_diagnostics_v1, subscribe))
        || !((const zkp_diagnostics_v1 *)raw)->subscribe) return ZKP_INCOMPATIBLE;
    *out = (const zkp_diagnostics_v1 *)raw;
    return ZKP_OK;
}

/* Candidate tables for standalone ABI tests. ZKP_COMPILE, ZKP_MEMBER and
 * ZKP_VALUES are unavailable in the Browser host. */
#define ZKP_JS    1u
#define ZKP_WASM  2u
typedef zkp_status (ZKP_CALL *zkp_rewrite_fn)(void *instance, zkp_call *,
    uint32_t format, zkp_bytes url, zkp_bytes input);
typedef struct zkp_compile_v1 {
    zkp_header h;
    zkp_status (ZKP_CALL *subscribe)(void *context, uint32_t format, zkp_rewrite_fn);
    zkp_status (ZKP_CALL *replace)(zkp_call *, zkp_bytes output);
} zkp_compile_v1;

#define ZKP_BEFORE 1u
#define ZKP_AFTER  2u
typedef zkp_status (ZKP_CALL *zkp_member_fn)(void *instance, zkp_call *,
    uint32_t phase, zkp_bytes name);
typedef struct zkp_member_v1 {
    zkp_header h;
    zkp_status (ZKP_CALL *subscribe)(void *context, zkp_bytes selector,
                                     zkp_member_fn before, zkp_member_fn after);
} zkp_member_v1;

/* Nonzero references live for one callback only. Never pointers to V8. */
typedef uint64_t zkp_value;
typedef struct zkp_values_v1 {
    zkp_header h;
    zkp_status (ZKP_CALL *argc)(zkp_call *, uint32_t *out);
    zkp_status (ZKP_CALL *arg)(zkp_call *, uint32_t index, zkp_value *out);
    zkp_status (ZKP_CALL *result)(zkp_call *, zkp_value *out);
    zkp_status (ZKP_CALL *type)(zkp_call *, zkp_value, zkp_bytes *out);
    zkp_status (ZKP_CALL *new_number)(zkp_call *, double, zkp_value *out);
    zkp_status (ZKP_CALL *set_arg)(zkp_call *, uint32_t index, zkp_value);
    zkp_status (ZKP_CALL *set_result)(zkp_call *, zkp_value);
    zkp_status (ZKP_CALL *raise)(zkp_call *, zkp_bytes name, zkp_bytes message);
} zkp_values_v1;

static inline zkp_status zkp_get_compile(const zkp_host_v1 *host,
                                         const zkp_compile_v1 **out) {
    const void *raw = NULL;
    const zkp_compile_v1 *api;
    zkp_status status;
    if (!out) return ZKP_INVALID;
    *out = NULL;
    if (!host || !zkp_has(&host->h, ZKP_HOST, 1, 0, ZKP_END(zkp_host_v1, log))
        || !host->query || !host->log) return ZKP_INCOMPATIBLE;
    status = host->query(host->context, ZKP_COMPILE, 1, 0, &raw);
    if (status != ZKP_OK) return status;
    if (!zkp_has((const zkp_header *)raw, ZKP_COMPILE, 1, 0,
                 ZKP_END(zkp_compile_v1, replace))) return ZKP_INCOMPATIBLE;
    api = (const zkp_compile_v1 *)raw;
    if (!api->subscribe || !api->replace) return ZKP_INCOMPATIBLE;
    *out = api;
    return ZKP_OK;
}
#ifdef __cplusplus
}
#endif
#endif
