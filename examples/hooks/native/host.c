#include "zebkit/plugin.h"
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#define CHECK(e) do { assert(e); ++checks; } while(0)
static int checks;
struct zkp_call { int changed; size_t len; char copy[32]; };
typedef struct {
    zkp_host_v1 host;
    zkp_compile_v1 compile;
    zkp_rewrite_fn pending, active;
    const zkp_plugin_v1 *plugin;
    void *state;
    int starting, stops, deny;
} slot;

static zkp_status replace(zkp_call *call, zkp_bytes out) {
    if (call->changed) return ZKP_WRONG_STATE;
    if (out.len > sizeof(call->copy)) return ZKP_LIMIT;
    if (out.len && !out.data) return ZKP_INVALID;
    if (out.len) memcpy(call->copy,out.data,out.len);
    call->len=out.len; call->changed=1; return ZKP_OK;
}
static zkp_status subscribe(void *ctx, uint32_t fmt, zkp_rewrite_fn fn) {
    slot *s=ctx;
    if (!s->starting || s->pending) return ZKP_WRONG_STATE;
    if (fmt!=ZKP_JS || !fn) return ZKP_INVALID;
    s->pending=fn; return ZKP_OK;
}
static zkp_status query(void *ctx, uint32_t kind, uint32_t major, uint32_t min, const void **out) {
    slot *s=ctx;
    *out=NULL;
    if (kind!=ZKP_COMPILE) return ZKP_UNSUPPORTED;
    if (s->deny) return ZKP_DENIED;
    if (major!=1 || min>s->compile.h.minor) return ZKP_INCOMPATIBLE;
    *out=&s->compile; return ZKP_OK;
}
static zkp_status log_msg(void *ctx, zkp_bytes topic, zkp_bytes msg) {
    slot *s=ctx;
    assert(!s->active && topic.len==4 && !memcmp(topic.data,"demo",4));
    assert(msg.len==4 && !memcmp(msg.data,"stop",4));
    ++s->stops; return ZKP_OK;
}
static void init(slot *s) {
    *s=(slot){.host={ZKP_V1(zkp_host_v1,ZKP_HOST),s,query,log_msg},
              .compile={ZKP_V1(zkp_compile_v1,ZKP_COMPILE),subscribe,replace}};
}
static int load(slot *s,const zkp_plugin_v1 *p) {
    if (!p || !zkp_has(&p->h,ZKP_PLUGIN,1,0,ZKP_END(zkp_plugin_v1,stop))
        || !p->start || !p->stop || p->reserved || !p->id.data || !p->id.len
        || p->min_host_minor>s->host.h.minor) return ZKP_INCOMPATIBLE;
    if (s->plugin || s->starting) return ZKP_WRONG_STATE;
    s->starting=1;
    void *state=NULL;
    int status=p->start(&s->host,ZKP_LITERAL("{}"),&state);
    s->starting=0;
    if (status==ZKP_OK) {
        s->plugin=p; s->state=state; s->active=s->pending;
    }
    s->pending=NULL;
    return status;
}
static void finish(slot *s) {
    if (!s->plugin) return;
    const zkp_plugin_v1 *p=s->plugin;
    s->active=NULL; s->plugin=NULL;
    p->stop(s->state); s->state=NULL;
}
static int dispatch(slot *s, zkp_bytes in, zkp_call *result) {
    zkp_call scratch={0};
    int status=s->active(s->state,&scratch,ZKP_JS,ZKP_LITERAL("local:"),in);
    if (status==ZKP_OK && scratch.changed) *result=scratch;
    return status;
}
static int32_t fail_rewrite(void *v,zkp_call *c,uint32_t f,zkp_bytes u,zkp_bytes in) {
    (void)v;(void)f;(void)u;
    CHECK(replace(c,in)==0);
    return ZKP_FAILED;
}
static int32_t fail_start(const zkp_host_v1 *h,zkp_bytes cfg,void **out) {
    (void)cfg;(void)out;
    CHECK(subscribe(h->context,ZKP_JS,fail_rewrite)==0);
    return ZKP_FAILED;
}
static void finish_dummy(void *ctx) { (void)ctx; assert(0); }
static void negative(void) {
    slot s; init(&s);
    const zkp_compile_v1 *api=NULL;
    const void *out=&s;
    CHECK(query(&s,99,1,0,&out)==ZKP_UNSUPPORTED && !out);
    CHECK(query(&s,ZKP_COMPILE,1,1,&out)==ZKP_INCOMPATIBLE && !out);
    CHECK(query(&s,ZKP_COMPILE,2,0,&out)==ZKP_INCOMPATIBLE);
    s.deny=1;
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_DENIED && !api);
    s.deny=0;
    s.host.h.size=0;
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_INCOMPATIBLE);
    init(&s); s.compile.h.size=offsetof(zkp_compile_v1,replace);
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_INCOMPATIBLE);
    init(&s); s.compile.replace=NULL;
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_INCOMPATIBLE);
    init(&s); s.compile.h.kind=ZKP_VALUES;
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_INCOMPATIBLE);
    init(&s); s.compile.h.minor=3;
    CHECK(zkp_get_compile(&s.host,&api)==ZKP_OK && api==&s.compile);
    zkp_plugin_v1 p={ZKP_V1(zkp_plugin_v1,ZKP_PLUGIN),{"test",4},0,0,fail_start,finish_dummy};
    CHECK(load(&s,&p)==ZKP_FAILED && !s.pending && !s.active && !s.plugin);
    finish(&s);
    CHECK(s.stops==0);
    p.h.size=offsetof(zkp_plugin_v1,stop);
    CHECK(load(&s,&p)==ZKP_INCOMPATIBLE);
    p.h.size=sizeof p; p.h.major=2;
    CHECK(load(&s,&p)==ZKP_INCOMPATIBLE);
    p.h.major=1; p.min_host_minor=2;
    CHECK(load(&s,&p)==ZKP_INCOMPATIBLE);
    CHECK(subscribe(&s,ZKP_JS,fail_rewrite)==ZKP_WRONG_STATE);
    zkp_call c={0};
    CHECK(replace(&c,zkp_slice(NULL,1))==ZKP_INVALID);
    CHECK(replace(&c,zkp_slice(NULL,0))==0 && c.changed && !c.len);
    CHECK(replace(&c,ZKP_LITERAL("again"))==ZKP_WRONG_STATE);
    c=(zkp_call){0};
    CHECK(replace(&c,ZKP_LITERAL("a\0b"))==0 && c.len==3 && c.copy[2]=='b');
    c=(zkp_call){0};
    CHECK(replace(&c,ZKP_LITERAL("123456789012345678901234567890123"))==ZKP_LIMIT && !c.changed);
    s.active=fail_rewrite;
    CHECK(dispatch(&s,ZKP_LITERAL("fail"),&c)==ZKP_FAILED && !c.changed);
}
typedef struct {
    const zkp_plugin_v1 *plugin;
    int compile;
} worker_args;

/* Each worker owns its instance. Shutdown is on the owning thread after
 * its final call, while other instances can still be running. */
static void *worker(void *data) {
    const worker_args *args = data;
    for (int i = 0; i < 250; ++i) {
        slot s;
        init(&s);
        assert(load(&s, args->plugin) == ZKP_OK);
        if (args->compile) {
            zkp_call result = {0};
            assert(dispatch(&s, ZKP_LITERAL("demo"), &result) == ZKP_OK);
            assert(result.changed && result.len == 2 && !memcmp(result.copy, "ok", 2));
        }
        finish(&s);
        finish(&s);
        assert(s.stops == 1 && !s.pending && !s.active && !s.state);
    }
    return NULL;
}

static void exercise(const char *file, int compile) {
    void *lib=dlopen(file,RTLD_NOW|RTLD_LOCAL);
    if (!lib) fprintf(stderr,"%s\n",dlerror());
    CHECK(lib);
    zkp_entry_v1 entry=(zkp_entry_v1)dlsym(lib,"zebkit_plugin_query_v1");
    CHECK(entry);
    const zkp_plugin_v1 *p=entry();
    CHECK(p && p==entry());
    slot a,b; init(&a); init(&b); b.host.h.minor=1;
    CHECK(load(&a,p)==0 && load(&b,p)==0);
    CHECK(load(&a,p)==ZKP_WRONG_STATE);
    CHECK(a.state!=b.state);
    if (compile) {
        zkp_call c={0};
        CHECK(a.active && b.active);
        CHECK(dispatch(&a,ZKP_LITERAL("other"),&c)==0 && !c.changed);
        CHECK(dispatch(&a,ZKP_LITERAL("demo"),&c)==0 && c.changed && c.len==2 && !memcmp(c.copy,"ok",2));
        slot denied; init(&denied); denied.deny=1;
        CHECK(load(&denied,p)==ZKP_DENIED && !denied.active);
    }
    if (compile) {
        struct { zkp_plugin_v1 base; uint64_t extra; } newer={*p,0};
        newer.base.h.size=sizeof newer;
        newer.base.h.minor=1;
        slot old; init(&old);
        CHECK(load(&old,&newer.base)==ZKP_OK);
        finish(&old);
        CHECK(old.stops==1);
        newer.base.min_host_minor=1;
        CHECK(load(&old,&newer.base)==ZKP_INCOMPATIBLE);
        struct { zkp_host_v1 base; uint64_t extra; } extended={old.host,0};
        extended.base.h.size=sizeof extended;
        extended.base.h.minor=1;
        void *state=NULL;
        old.starting=1;
        CHECK(p->start(&extended.base,ZKP_LITERAL("{}"),&state)==ZKP_OK);
        old.starting=0; old.pending=NULL;
        p->stop(state);
        CHECK(old.stops==2);
    }
    finish(&a);finish(&a);
    CHECK(a.stops==1 && b.stops==0);
    finish(&b);
    CHECK(b.stops==1);
    worker_args args = {p, compile};
    pthread_t threads[4];
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, worker, &args) == 0);
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    printf("PASS 1000 concurrent instance lifetimes in %s\n", file);
}
int main(void) {
    negative();
    exercise("./c.so",1); exercise("./cpp.so",1); exercise("./rust.so",0);
    printf("PASS %d checks (C, C++, Rust)\n",checks);
}
