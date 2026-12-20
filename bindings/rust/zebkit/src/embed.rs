//! Unified high-performance web embedding (`<zebkit/embed.h>`).

use crate::{c_string, string_from, sys, Error, View};
use std::os::raw::{c_char, c_void};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EmbedMode {
    None,
    Frame,
    Underlay,
    Overlay,
    Native,
    Surface,
}

impl EmbedMode {
    pub fn to_raw(self) -> sys::zebkit_embed_mode {
        match self {
            EmbedMode::None => sys::ZEBKIT_EMBED_NONE,
            EmbedMode::Frame => sys::ZEBKIT_EMBED_FRAME,
            EmbedMode::Underlay => sys::ZEBKIT_EMBED_UNDERLAY,
            EmbedMode::Overlay => sys::ZEBKIT_EMBED_OVERLAY,
            EmbedMode::Native => sys::ZEBKIT_EMBED_NATIVE,
            EmbedMode::Surface => sys::ZEBKIT_EMBED_SURFACE,
        }
    }

    pub fn from_raw(raw: sys::zebkit_embed_mode) -> Self {
        match raw {
            sys::ZEBKIT_EMBED_FRAME => EmbedMode::Frame,
            sys::ZEBKIT_EMBED_UNDERLAY => EmbedMode::Underlay,
            sys::ZEBKIT_EMBED_OVERLAY => EmbedMode::Overlay,
            sys::ZEBKIT_EMBED_NATIVE => EmbedMode::Native,
            sys::ZEBKIT_EMBED_SURFACE => EmbedMode::Surface,
            _ => EmbedMode::None,
        }
    }
}

#[derive(Debug, Clone, Copy, Default)]
pub struct EmbedLayout {
    pub bounds: Option<(i32, i32, i32, i32)>,
    pub clip: Option<(i32, i32, i32, i32)>,
    pub corner_radii: Option<[f32; 4]>,
    pub visible: Option<bool>,
    pub z_index: Option<i32>,
    pub scale: Option<f32>,
}

impl EmbedLayout {
    pub(crate) fn to_raw(&self) -> sys::zebkit_embed_layout {
        let mut mask = 0u32;
        let bounds = match self.bounds {
            Some((x, y, width, height)) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_BOUNDS;
                sys::zebkit_rect { x, y, width, height }
            }
            None => sys::zebkit_rect::default(),
        };
        let clip = match self.clip {
            Some((x, y, width, height)) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_CLIP;
                sys::zebkit_rect { x, y, width, height }
            }
            None => sys::zebkit_rect::default(),
        };
        let corner_radii = match self.corner_radii {
            Some(r) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_CORNER_RADII;
                r
            }
            None => [0.0; 4],
        };
        let visible = match self.visible {
            Some(v) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_VISIBLE;
                v
            }
            None => false,
        };
        let z_index = match self.z_index {
            Some(z) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_Z_INDEX;
                z
            }
            None => 0,
        };
        let scale = match self.scale {
            Some(s) => {
                mask |= sys::ZEBKIT_EMBED_LAYOUT_SCALE;
                s
            }
            None => 0.0,
        };
        sys::zebkit_embed_layout {
            struct_size: std::mem::size_of::<sys::zebkit_embed_layout>() as u32,
            mask,
            bounds,
            clip,
            corner_radii,
            visible,
            z_index,
            scale,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct EmbedState {
    pub mode: EmbedMode,
    pub attached: bool,
    pub ready: bool,
    pub capabilities: u32,
}

/// Bitmask of `ZEBKIT_EMBED_CAP_*` supported for `mode` in this process.
pub fn capabilities(mode: EmbedMode) -> u32 {
    unsafe { sys::zebkit_embed_capabilities(mode.to_raw()) }
}

unsafe extern "C" fn on_embed_ready<F: FnOnce(Result<(), String>)>(
    _view: *mut sys::zebkit_view,
    ok: bool,
    error: *const c_char,
    data: *mut c_void,
) {
    let cb = unsafe { Box::from_raw(data.cast::<F>()) };
    let _ = crate::guard(|| {
        if ok {
            cb(Ok(()));
        } else {
            let msg = unsafe { string_from(error) }
                .unwrap_or_else(|| "embed attach failed".to_string());
            cb(Err(msg));
        }
    });
}

impl View {
    /// Mounts this view inside an `<iframe name="frame_name">` slot in
    /// `parent`'s document (`ZEBKIT_EMBED_FRAME` / Chromium `InnerWebContents`).
    pub fn embed_attach_frame<F: FnOnce(Result<(), String>) + 'static>(
        &self,
        parent: &View,
        frame_name: &str,
        on_ready: F,
    ) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let parent_raw = parent.raw().ok_or_else(|| Error::new("the parent view is closed"))?;
        let name = c_string(frame_name);
        let target = sys::zebkit_embed_target {
            struct_size: std::mem::size_of::<sys::zebkit_embed_target>() as u32,
            mode: sys::ZEBKIT_EMBED_FRAME,
            parent: parent_raw,
            frame_name: name.as_ptr(),
            native_parent: 0,
            initial: sys::zebkit_embed_layout::default(),
        };
        let data = Box::into_raw(Box::new(on_ready));
        let mut error = std::ptr::null_mut();
        let ok = unsafe {
            sys::zebkit_embed_attach(
                raw,
                &target,
                Some(on_embed_ready::<F>),
                data.cast(),
                &mut error,
            )
        };
        if ok {
            Ok(())
        } else {
            drop(unsafe { Box::from_raw(data) });
            Err(unsafe { crate::take_error(error, "frame embed attach refused") })
        }
    }

    /// Attaches this view in `Underlay` or `Overlay` mode inside `parent`.
    pub fn embed_attach(
        &self,
        parent: &View,
        mode: EmbedMode,
        layout: Option<&EmbedLayout>,
    ) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let parent_raw = parent.raw().ok_or_else(|| Error::new("the parent view is closed"))?;
        let target = sys::zebkit_embed_target {
            struct_size: std::mem::size_of::<sys::zebkit_embed_target>() as u32,
            mode: mode.to_raw(),
            parent: parent_raw,
            frame_name: std::ptr::null(),
            native_parent: 0,
            initial: layout.map(EmbedLayout::to_raw).unwrap_or_default(),
        };
        let mut error = std::ptr::null_mut();
        let ok = unsafe {
            sys::zebkit_embed_attach(raw, &target, None, std::ptr::null_mut(), &mut error)
        };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed attach refused") })
        }
    }

    /// Reparents this view into a host native window/view handle (`ZEBKIT_EMBED_NATIVE`).
    pub fn embed_attach_native(
        &self,
        native_parent: usize,
        layout: Option<&EmbedLayout>,
    ) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let target = sys::zebkit_embed_target {
            struct_size: std::mem::size_of::<sys::zebkit_embed_target>() as u32,
            mode: sys::ZEBKIT_EMBED_NATIVE,
            parent: std::ptr::null_mut(),
            frame_name: std::ptr::null(),
            native_parent,
            initial: layout.map(EmbedLayout::to_raw).unwrap_or_default(),
        };
        let mut error = std::ptr::null_mut();
        let ok = unsafe {
            sys::zebkit_embed_attach(raw, &target, None, std::ptr::null_mut(), &mut error)
        };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed attach native refused") })
        }
    }

    /// Configures an off-screen view for GPU surface embedding (`ZEBKIT_EMBED_SURFACE`).
    pub fn embed_attach_surface(&self, layout: Option<&EmbedLayout>) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let target = sys::zebkit_embed_target {
            struct_size: std::mem::size_of::<sys::zebkit_embed_target>() as u32,
            mode: sys::ZEBKIT_EMBED_SURFACE,
            parent: std::ptr::null_mut(),
            frame_name: std::ptr::null(),
            native_parent: 0,
            initial: layout.map(EmbedLayout::to_raw).unwrap_or_default(),
        };
        let mut error = std::ptr::null_mut();
        let ok = unsafe {
            sys::zebkit_embed_attach(raw, &target, None, std::ptr::null_mut(), &mut error)
        };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed attach surface refused") })
        }
    }

    /// Detaches this view from its embedding host.
    pub fn embed_detach(&self, restore_window: bool) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let mut error = std::ptr::null_mut();
        let ok = unsafe { sys::zebkit_embed_detach(raw, restore_window, &mut error) };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed detach refused") })
        }
    }

    /// Atomically updates embedded geometry, clip rect, rounded corners, visibility, or scale.
    pub fn embed_update(&self, layout: &EmbedLayout) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let raw_layout = layout.to_raw();
        let mut error = std::ptr::null_mut();
        let ok = unsafe { sys::zebkit_embed_update(raw, &raw_layout, &mut error) };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed update refused") })
        }
    }

    /// Sets binary hit-test exclusion rectangles (DIPs) on this parent view for underlay children.
    pub fn embed_set_hit_exclusions(&self, rects: &[(i32, i32, i32, i32)]) -> Result<(), Error> {
        let raw = self.raw().ok_or_else(|| Error::new("the view is closed"))?;
        let raw_rects: Vec<sys::zebkit_rect> = rects
            .iter()
            .map(|&(x, y, width, height)| sys::zebkit_rect { x, y, width, height })
            .collect();
        let mut error = std::ptr::null_mut();
        let ok = unsafe {
            sys::zebkit_embed_set_hit_exclusions(
                raw,
                raw_rects.as_ptr(),
                raw_rects.len(),
                &mut error,
            )
        };
        if ok {
            Ok(())
        } else {
            Err(unsafe { crate::take_error(error, "embed hit exclusions refused") })
        }
    }

    /// Begins a batch of embedded layout/order updates inside this parent view.
    pub fn embed_begin_batch(&self) {
        if let Some(raw) = self.raw() {
            unsafe { sys::zebkit_embed_begin_batch(raw) };
        }
    }

    /// Commits a batch started with [`View::embed_begin_batch`].
    pub fn embed_end_batch(&self) {
        if let Some(raw) = self.raw() {
            unsafe { sys::zebkit_embed_end_batch(raw) };
        }
    }

    /// Returns this view's current embedding state.
    pub fn embed_state(&self) -> Option<EmbedState> {
        let raw = self.raw()?;
        let mut state = sys::zebkit_embed_state {
            struct_size: std::mem::size_of::<sys::zebkit_embed_state>() as u32,
            ..Default::default()
        };
        if unsafe { sys::zebkit_embed_get_state(raw, &mut state) } {
            Some(EmbedState {
                mode: EmbedMode::from_raw(state.mode),
                attached: state.attached,
                ready: state.ready,
                capabilities: state.capabilities,
            })
        } else {
            None
        }
    }
}
