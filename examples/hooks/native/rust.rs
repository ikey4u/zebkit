#![allow(private_interfaces)]
use std::ffi::{c_char,c_void};
#[repr(C)]
struct Header { size:u32, major:u32, minor:u32, kind:u32 }
#[repr(C)]
struct Bytes { data:*const c_char, len:usize }
fn bytes(s: &'static [u8]) -> Bytes { Bytes{data:s.as_ptr().cast(),len:s.len()} }
#[repr(C)]
struct Host {
    h: Header, ctx:*mut c_void,
    query:unsafe extern "C" fn(*mut c_void,u32,u32,u32,*mut *const c_void)->i32,
    log:unsafe extern "C" fn(*mut c_void,Bytes,Bytes)->i32,
}
#[repr(C)]
struct Plugin {
    h: Header, id:Bytes, min_host_minor:u32, reserved:u32,
    start:unsafe extern "C" fn(*const Host,Bytes,*mut *mut c_void)->i32,
    stop:unsafe extern "C" fn(*mut c_void),
}
// Immutable descriptor contains only static data and function pointers.
unsafe impl Sync for Plugin {}
unsafe extern "C" fn start(p:*const Host, _:Bytes, out:*mut *mut c_void)->i32 {
    if p.is_null() || out.is_null() {return -1}
    let h=&*p.cast::<Header>();
    if h.size < size_of::<Host>() as u32 || h.major!=1 || h.kind!=1 {return -2}
    *out=p.cast_mut().cast();
    0
}
unsafe extern "C" fn stop(p:*mut c_void) {
    let host=&*p.cast::<Host>();
    (host.log)(host.ctx,bytes(b"demo"),bytes(b"stop"));
}
#[no_mangle]
pub extern "C" fn zebkit_plugin_query_v1()->*const Plugin {
    static P:Plugin=Plugin{
        h:Header{size:size_of::<Plugin>() as u32,major:1,minor:0,kind:2},
        id:Bytes{data:b"demo.rust".as_ptr().cast(),len:9},
        min_host_minor:0,reserved:0,start,stop
    };
    &P
}
