package zebkit

/*
#include "bridge.h"
*/
import "C"
import "unsafe"

// EmbedMode selects how a view is embedded (<zebkit/embed.h>).
type EmbedMode int

const (
	EmbedNone     EmbedMode = C.ZEBKIT_EMBED_NONE
	EmbedFrame    EmbedMode = C.ZEBKIT_EMBED_FRAME
	EmbedUnderlay EmbedMode = C.ZEBKIT_EMBED_UNDERLAY
	EmbedOverlay  EmbedMode = C.ZEBKIT_EMBED_OVERLAY
	EmbedNative   EmbedMode = C.ZEBKIT_EMBED_NATIVE
	EmbedSurface  EmbedMode = C.ZEBKIT_EMBED_SURFACE
)

const (
	EmbedCapSupported      uint32 = C.ZEBKIT_EMBED_CAP_SUPPORTED
	EmbedCapReparent       uint32 = C.ZEBKIT_EMBED_CAP_REPARENT
	EmbedCapDomCompositing uint32 = C.ZEBKIT_EMBED_CAP_DOM_COMPOSITING
	EmbedCapClipRounded    uint32 = C.ZEBKIT_EMBED_CAP_CLIP_ROUNDED
	EmbedCapZeroCopyGpu    uint32 = C.ZEBKIT_EMBED_CAP_ZERO_COPY_GPU
)

const (
	EmbedLayoutBounds       uint32 = C.ZEBKIT_EMBED_LAYOUT_BOUNDS
	EmbedLayoutClip         uint32 = C.ZEBKIT_EMBED_LAYOUT_CLIP
	EmbedLayoutCornerRadii  uint32 = C.ZEBKIT_EMBED_LAYOUT_CORNER_RADII
	EmbedLayoutVisible      uint32 = C.ZEBKIT_EMBED_LAYOUT_VISIBLE
	EmbedLayoutZIndex       uint32 = C.ZEBKIT_EMBED_LAYOUT_Z_INDEX
	EmbedLayoutScale        uint32 = C.ZEBKIT_EMBED_LAYOUT_SCALE
)

// EmbedLayout updates an embedded view's geometry, clip, rounded corners,
// visibility, z-index, or scale.
type EmbedLayout struct {
	Mask        uint32
	Bounds      Rect
	Clip        Rect
	CornerRadii [4]float32
	Visible     bool
	ZIndex      int32
	Scale       float32
}

// EmbedState describes a view's current embedding state.
type EmbedState struct {
	Mode         EmbedMode
	Attached     bool
	Ready        bool
	Capabilities uint32
}

// EmbedCapabilities reports the supported ZEBKIT_EMBED_CAP_* bits for mode.
func EmbedCapabilities(mode EmbedMode) uint32 {
	return uint32(C.zebkit_embed_capabilities(C.zebkit_embed_mode(mode)))
}

func toCEmbedLayout(l *EmbedLayout) C.zebkit_embed_layout {
	var out C.zebkit_embed_layout
	out.struct_size = C.uint32_t(unsafe.Sizeof(out))
	if l == nil {
		return out
	}
	out.mask = C.uint32_t(l.Mask)
	out.bounds = C.zebkit_rect{x: C.int32_t(l.Bounds.X), y: C.int32_t(l.Bounds.Y), width: C.int32_t(l.Bounds.Width), height: C.int32_t(l.Bounds.Height)}
	out.clip = C.zebkit_rect{x: C.int32_t(l.Clip.X), y: C.int32_t(l.Clip.Y), width: C.int32_t(l.Clip.Width), height: C.int32_t(l.Clip.Height)}
	for i := 0; i < 4; i++ {
		out.corner_radii[i] = C.float(l.CornerRadii[i])
	}
	out.visible = C.bool(l.Visible)
	out.z_index = C.int32_t(l.ZIndex)
	out.scale = C.float(l.Scale)
	return out
}

// EmbedAttach attaches v using target mode and options.
func (v *View) EmbedAttach(mode EmbedMode, parent *View, frameName string, nativeParent uintptr, initial *EmbedLayout, onReady func(error)) error {
	raw, live := v.raw()
	if !live {
		return ErrClosed
	}
	var target C.zebkit_embed_target
	target.struct_size = C.uint32_t(unsafe.Sizeof(target))
	target.mode = C.zebkit_embed_mode(mode)
	if parent != nil {
		praw, live := parent.raw()
		if !live {
			return ErrClosed
		}
		target.parent = praw
	}
	var cname *C.char
	if frameName != "" {
		cname = C.CString(frameName)
		defer C.free(unsafe.Pointer(cname))
		target.frame_name = cname
	}
	target.native_parent = C.uintptr_t(nativeParent)
	target.initial = toCEmbedLayout(initial)

	var callback C.zebkit_embed_ready_fn
	h := onceHandle(onReady)
	if h != 0 {
		callback = C.zebkit_embed_ready_fn(C.zk_embed_ready)
	}
	var pending *slot
	var previous C.uintptr_t
	if mode == EmbedFrame {
		// A pending frame attach can be explicitly detached without a callback.
		pending = v.slot("embed-ready")
		previous, pending.h = pending.h, h
	}
	var message *C.char
	ok := C.zebkit_embed_attach(raw, &target, callback, data(h), &message)
	if !ok {
		if pending != nil {
			pending.h = previous
		}
		release(h)
		return failed(ok, message, "embed attach refused")
	}
	release(previous)
	return failed(ok, message, "embed attach refused")
}

// EmbedDetach detaches v from its embedding host.
func (v *View) EmbedDetach(restoreWindow bool) error {
	raw, live := v.raw()
	if !live {
		return ErrClosed
	}
	var message *C.char
	pending := v.slots["embed-ready"]
	var h C.uintptr_t
	if pending != nil {
		h = pending.h
	}
	ok := C.zebkit_embed_detach(raw, C.bool(restoreWindow), &message)
	if ok && pending != nil && pending.h == h {
		pending.clear()
	}
	return failed(ok, message, "embed detach refused")
}

// EmbedUpdate atomically updates v's embedded layout.
func (v *View) EmbedUpdate(layout *EmbedLayout) error {
	raw, live := v.raw()
	if !live {
		return ErrClosed
	}
	cl := toCEmbedLayout(layout)
	var message *C.char
	return failed(C.zebkit_embed_update(raw, &cl, &message), message, "embed update refused")
}

// EmbedSetHitExclusions sets binary hit-test exclusion rectangles on parent view v.
func (v *View) EmbedSetHitExclusions(rects []Rect) error {
	raw, live := v.raw()
	if !live {
		return ErrClosed
	}
	var ptr *C.zebkit_rect
	var crects []C.zebkit_rect
	if len(rects) > 0 {
		crects = make([]C.zebkit_rect, len(rects))
		for i, r := range rects {
			crects[i] = C.zebkit_rect{x: C.int32_t(r.X), y: C.int32_t(r.Y), width: C.int32_t(r.Width), height: C.int32_t(r.Height)}
		}
		ptr = &crects[0]
	}
	var message *C.char
	return failed(C.zebkit_embed_set_hit_exclusions(raw, ptr, C.size_t(len(crects)), &message), message, "embed hit exclusions refused")
}

// EmbedBeginBatch coalesces layout/order updates for children embedded in v.
func (v *View) EmbedBeginBatch() {
	if raw, live := v.raw(); live {
		C.zebkit_embed_begin_batch(raw)
	}
}

// EmbedEndBatch commits a batch started with EmbedBeginBatch.
func (v *View) EmbedEndBatch() {
	if raw, live := v.raw(); live {
		C.zebkit_embed_end_batch(raw)
	}
}

// EmbedState queries v's current embedding state.
func (v *View) EmbedState() (EmbedState, bool) {
	raw, live := v.raw()
	if !live {
		return EmbedState{}, false
	}
	var st C.zebkit_embed_state
	st.struct_size = C.uint32_t(unsafe.Sizeof(st))
	if !bool(C.zebkit_embed_get_state(raw, &st)) {
		return EmbedState{}, false
	}
	return EmbedState{
		Mode:         EmbedMode(st.mode),
		Attached:     bool(st.attached),
		Ready:        bool(st.ready),
		Capabilities: uint32(st.capabilities),
	}, true
}
