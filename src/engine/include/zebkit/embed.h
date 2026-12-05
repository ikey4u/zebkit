/*
 * zebkit: unified high-performance web embedding (<zebkit/embed.h>).
 *
 * A single versioned C ABI covering all native web embedding modes:
 *
 *   ZEBKIT_EMBED_FRAME     Mounts @view as an inner WebContents inside an
 *                          <iframe name="..."> slot of @parent's document
 *                          (Chromium WebContentsViewChildFrame / Viz single
 *                          compositor tree): zero-lag CSS layout sync, native
 *                          DOM hit-testing, z-index, border-radius, overflow
 *                          clipping, opacity/transform animations, and
 *                          backdrop-filter — while remaining a full isolated
 *                          WebContents unaffected by X-Frame-Options / CSP.
 *   ZEBKIT_EMBED_UNDERLAY  Attaches @view underneath @parent's transparent UI
 *                          layer with optional hardware clip/corner radii and
 *                          binary hit-exclusion rectangles; supports reparent
 *                          and detach back into its own window without reload.
 *   ZEBKIT_EMBED_OVERLAY   Attaches @view above @parent's page with optional
 *                          hardware clip/corner radii; supports reparent and
 *                          detach.
 *   ZEBKIT_EMBED_NATIVE    Reparents @view into a host toolkit native handle
 *                          (X11 Window, Win32 HWND, AppKit NSView*).
 *   ZEBKIT_EMBED_SURFACE   Zero-copy shared GPU surface (<zebkit/offscreen.h>:
 *                          IOSurface, dmabuf, D3D11, or shared memory) for
 *                          canvases, spatial boards, and multi-process hosts.
 *
 * Threads, strings and ownership are <zebkit/zebkit.h>'s: every call runs on
 * the engine's thread, and returned @error strings are freed with zebkit_free().
 */

#ifndef ZEBKIT_EMBED_H
#define ZEBKIT_EMBED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "offscreen.h"
#include "zebkit.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ZEBKIT_EMBED_NONE = 0,
    ZEBKIT_EMBED_FRAME = 1,
    ZEBKIT_EMBED_UNDERLAY = 2,
    ZEBKIT_EMBED_OVERLAY = 3,
    ZEBKIT_EMBED_NATIVE = 4,
    ZEBKIT_EMBED_SURFACE = 5,
} zebkit_embed_mode;

typedef enum {
    /* Mode is available in this process and display session. */
    ZEBKIT_EMBED_CAP_SUPPORTED = 1u << 0,
    /* Supports detaching or moving to another parent without reloading. */
    ZEBKIT_EMBED_CAP_REPARENT = 1u << 1,
    /* Shares the parent document's Viz compositor tree (CSS z-index/blur/clip). */
    ZEBKIT_EMBED_CAP_DOM_COMPOSITING = 1u << 2,
    /* Supports hardware clip rectangles and rounded corner radii. */
    ZEBKIT_EMBED_CAP_CLIP_ROUNDED = 1u << 3,
    /* Exports zero-copy GPU textures / shared surfaces (<zebkit/offscreen.h>). */
    ZEBKIT_EMBED_CAP_ZERO_COPY_GPU = 1u << 4,
} zebkit_embed_caps;

typedef enum {
    ZEBKIT_EMBED_LAYOUT_BOUNDS = 1u << 0,
    ZEBKIT_EMBED_LAYOUT_CLIP = 1u << 1,
    ZEBKIT_EMBED_LAYOUT_CORNER_RADII = 1u << 2,
    ZEBKIT_EMBED_LAYOUT_VISIBLE = 1u << 3,
    ZEBKIT_EMBED_LAYOUT_Z_INDEX = 1u << 4,
    ZEBKIT_EMBED_LAYOUT_SCALE = 1u << 5,
} zebkit_embed_layout_mask;

typedef struct {
    /* Set to sizeof(zebkit_embed_layout); 0 is accepted as the full struct. */
    uint32_t struct_size;
    /* Bitmask of zebkit_embed_layout_mask fields to apply. */
    uint32_t mask;
    /* View bounds in parent content CSS DIPs (UNDERLAY/OVERLAY/NATIVE/SURFACE). */
    zebkit_rect bounds;
    /* Optional clip rect relative to view origin (empty width/height clears clip). */
    zebkit_rect clip;
    /* Rounded corner radii in DIPs: top-left, top-right, bottom-right, bottom-left. */
    float corner_radii[4];
    bool visible;
    int32_t z_index;
    float scale;
} zebkit_embed_layout;

typedef struct {
    /* Set to sizeof(zebkit_embed_target); 0 is accepted as the full struct. */
    uint32_t struct_size;
    zebkit_embed_mode mode;
    /* Parent view for FRAME, UNDERLAY, and OVERLAY. */
    zebkit_view *parent;
    /* Slot <iframe name="..."> in @parent's document for FRAME mode. */
    const char *frame_name;
    /* Native parent handle (X11 Window, Win32 HWND, AppKit NSView*) for NATIVE. */
    uintptr_t native_parent;
    /* Optional initial layout (mask != 0 applies those fields atomically). */
    zebkit_embed_layout initial;
} zebkit_embed_target;

typedef struct {
    /* Set to sizeof(zebkit_embed_state); 0 is accepted as the full struct. */
    uint32_t struct_size;
    zebkit_embed_mode mode;
    bool attached;
    /* True once asynchronous attachment (e.g. FRAME handshake) has completed. */
    bool ready;
    uint32_t capabilities;
} zebkit_embed_state;

/* Called once an embed attach finishes (asynchronously for FRAME, immediately
 * before returning for synchronous modes when non-NULL). @error is NULL on
 * success and valid only for the duration of the callback. */
typedef void (*zebkit_embed_ready_fn)(zebkit_view *view, bool ok, const char *error, void *user_data);

/* Bitmask of zebkit_embed_caps supported for @mode on this platform/session. */
ZEBKIT_API uint32_t zebkit_embed_capabilities(zebkit_embed_mode mode);

/* Attaches @view according to @target. Returns false with a reason in @error
 * (free with zebkit_free()) on invalid arguments or immediate refusal. */
ZEBKIT_API bool zebkit_embed_attach(zebkit_view *view,
                                    const zebkit_embed_target *target,
                                    zebkit_embed_ready_fn on_ready,
                                    void *user_data,
                                    char **error);

/* Detaches @view from its current embedding host. For reparentable modes
 * (UNDERLAY, OVERLAY, NATIVE), @restore_window restores its own window when
 * true. For FRAME mode, tears down the inner frame attachment. */
ZEBKIT_API bool zebkit_embed_detach(zebkit_view *view, bool restore_window, char **error);

/* Atomically updates geometry, clip, rounded corners, visibility, z-index, or
 * scale according to @layout->mask. In FRAME mode, geometry and clipping are
 * driven directly by CSS on the host <iframe>; non-CSS fields are no-ops. */
ZEBKIT_API bool zebkit_embed_update(zebkit_view *view,
                                    const zebkit_embed_layout *layout,
                                    char **error);

/* Sets binary hit-test exclusion rectangles (parent content DIPs) on @parent
 * so UI overlays intercept pointer/wheel events above ZEBKIT_EMBED_UNDERLAY
 * children without JSON serialization. Unused in ZEBKIT_EMBED_FRAME mode. */
ZEBKIT_API bool zebkit_embed_set_hit_exclusions(zebkit_view *parent,
                                                const zebkit_rect *rects,
                                                size_t count,
                                                char **error);

/* Coalesces layout/order updates across multiple embedded views inside @parent
 * into a single native reorder/commit on zebkit_embed_end_batch(). */
ZEBKIT_API void zebkit_embed_begin_batch(zebkit_view *parent);
ZEBKIT_API void zebkit_embed_end_batch(zebkit_view *parent);

/* Writes @view's current embedding state into @out. */
ZEBKIT_API bool zebkit_embed_get_state(zebkit_view *view, zebkit_embed_state *out);

#ifdef __cplusplus
}
#endif

#endif /* ZEBKIT_EMBED_H */
