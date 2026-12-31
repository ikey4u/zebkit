//! A browser context of its own (`zebkit_context_new()`): cookies, storage,
//! cache and permissions, by default in memory, as an incognito window's, apart from the
//! engine's profile and from every other context. Playwright's BrowserContext.

use std::cell::Cell;
use std::os::raw::c_int;

use zebkit_rs as sys;

use crate::{c_string, engine::require_engine_thread, Error, View};

/// A context and the views made in it. [`Context::close`] closes them;
/// dropping a context does not.
pub struct Context {
    raw: Cell<*mut sys::zebkit_context>,
}

fn int(value: u32) -> c_int {
    c_int::try_from(value).unwrap_or(c_int::MAX)
}

impl Context {
    /// A new context, on the engine's thread.
    pub fn new() -> Result<Context, Error> {
        require_engine_thread("Context::new()");
        Self::create(std::ptr::null())
    }

    /// An isolated context with JSON storage options. See docs/API.md.
    pub fn new_with_options(options_json: &str) -> Result<Context, Error> {
        require_engine_thread("Context::new_with_options()");
        let options = std::ffi::CString::new(options_json)
            .map_err(|_| Error::new("invalid: NUL in context options"))?;
        Self::create(options.as_ptr())
    }

    fn create(options: *const std::os::raw::c_char) -> Result<Context, Error> {
        let mut error = std::ptr::null_mut();
        let raw = unsafe { sys::zebkit_context_new_with_options(options, &mut error) };
        if raw.is_null() {
            return Err(unsafe { crate::take_error(error, "the context options were refused") });
        }
        Ok(Context { raw: Cell::new(raw) })
    }

    fn raw(&self) -> *mut sys::zebkit_context {
        self.raw.get()
    }

    /// A view in this context, as [`View::new`].
    pub fn new_view(&self, url: Option<&str>, width: u32, height: u32) -> Option<View> {
        require_engine_thread("Context::new_view()");
        if self.raw().is_null() {
            return None;
        }
        let url = url.map(c_string);
        let raw = unsafe {
            sys::zebkit_view_new_in(self.raw(), url.as_ref().map_or(std::ptr::null(), |url| url.as_ptr()), int(width), int(height))
        };
        (!raw.is_null()).then(|| View::wrap(raw))
    }

    /// A view in this context whose window is made with `options_json`, as
    /// [`View::new_with_options`].
    pub fn new_view_with_options(&self, url: Option<&str>, options_json: &str) -> Result<View, Error> {
        require_engine_thread("Context::new_view_with_options()");
        if self.raw().is_null() {
            return Err(Error::new("the context is closed"));
        }
        View::new_with_options_in(self.raw(), url, options_json)
    }

    /// An off-screen view in this context, as [`View::new_offscreen`].
    pub fn new_offscreen_view(&self, url: Option<&str>, width: u32, height: u32, scale: f32) -> Result<View, Error> {
        require_engine_thread("Context::new_offscreen_view()");
        if self.raw().is_null() {
            return Err(Error::new("the context is closed"));
        }
        View::new_offscreen_in(self.raw(), url, width, height, scale)
    }

    /// Close now and invoke done after release on the engine thread.
    pub fn close_async<F: FnOnce() + 'static>(&self, done: F) -> Result<(), Error> {
        require_engine_thread("Context::close_async()");
        let raw = self.raw();
        if raw.is_null() {
            return Err(Error::new("closed: the context is closed"));
        }
        let data = Box::into_raw(Box::new(done));
        if !unsafe { sys::zebkit_context_close_async(raw, Some(crate::call_once::<F>), data.cast()) } {
            drop(unsafe { Box::from_raw(data) });
            return Err(Error::new("closed: the context is not active"));
        }
        self.raw.set(std::ptr::null_mut());
        Ok(())
    }

    /// Closes the context's views and preserves any persistent data.
    pub fn close(&self) {
        let raw = self.raw.replace(std::ptr::null_mut());
        if !raw.is_null() {
            unsafe { sys::zebkit_context_close(raw) }
        }
    }
}
