#include "zebkit/plugin.h"
#define SIZE(T,S) _Static_assert(sizeof(T)==S, #T)
#define FIELD(T,F,O) _Static_assert(offsetof(T,F)==O, #T "." #F)
SIZE(zkp_bytes,16);
SIZE(zkp_header,16);
SIZE(zkp_host_v1,40);
FIELD(zkp_host_v1,context,16);
FIELD(zkp_host_v1,query,24);
FIELD(zkp_host_v1,log,32);
SIZE(zkp_plugin_v1,56);
FIELD(zkp_plugin_v1,id,16);
FIELD(zkp_plugin_v1,min_host_minor,32);
FIELD(zkp_plugin_v1,start,40);
FIELD(zkp_plugin_v1,stop,48);
SIZE(zkp_diagnostics_v1,24);
FIELD(zkp_diagnostics_v1,subscribe,16);
SIZE(zkp_compile_v1,32);
SIZE(zkp_member_v1,24);
SIZE(zkp_values_v1,80);
