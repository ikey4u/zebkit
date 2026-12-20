// <zebkit/embed.h>: unified high-performance web embedding across DOM frame
// slots (InnerWebContents), underlay/overlay native layers, native toolkit
// handles, and zero-copy GPU shared surfaces.

#include "zebkit/engine/include/zebkit/embed.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "base/no_destructor.h"
#include "build/build_config.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "ui/gfx/geometry/rect.h"
#if BUILDFLAG(IS_OZONE)
#include "ui/ozone/public/ozone_platform.h"
#endif
#if BUILDFLAG(IS_LINUX)
#include "ui/linux/linux_ui_delegate.h"
#endif
#include "zebkit/engine/c_api_util.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/view.h"
#include "zebkit/engine/window.h"
#include "zebkit/engine/window_options.h"

namespace zebkit {

namespace {

struct FrameEmbedEntry {
  base::WeakPtr<zebkit_view> parent;
  std::string frame_name;
  bool ready = false;
  int cancel_id = 0;
  zebkit_embed_ready_fn on_ready = nullptr;
  void* user_data = nullptr;
};

std::map<const zebkit_view*, FrameEmbedEntry>& FrameEmbeds() {
  static base::NoDestructor<std::map<const zebkit_view*, FrameEmbedEntry>> embeds;
  return *embeds;
}

bool ValidStructSize(uint32_t given, size_t expected) {
  return given == 0 || given == expected;
}

bool HasPendingFrameForSlot(const zebkit_view* parent, const std::string& name) {
  for (const auto& [v, entry] : FrameEmbeds()) {
    if (!entry.ready && entry.parent.get() == parent && entry.frame_name == name)
      return true;
  }
  return false;
}

bool IsDescendantWebContents(content::WebContents* potential_descendant,
                             const content::WebContents* ancestor) {
  for (content::WebContents* cur = potential_descendant; cur;
       cur = cur->GetOuterWebContents()) {
    if (cur == ancestor)
      return true;
  }
  return false;
}

content::RenderFrameHost* FindChildFrameByName(zebkit_view* parent_view,
                                               const std::string& name) {
  content::WebContents* parent =
      parent_view ? parent_view->web_contents() : nullptr;
  if (!parent || name.empty())
    return nullptr;
  content::RenderFrameHost* found = nullptr;
  parent->ForEachRenderFrameHost([&](content::RenderFrameHost* rfh) {
    if (found)
      return;
    if (!rfh || !rfh->GetParent() || !rfh->IsRenderFrameLive())
      return;
    // Never look inside an already-attached inner WebContents.
    if (content::WebContents::FromRenderFrameHost(rfh) != parent)
      return;
    if (rfh->GetFrameName() == name)
      found = rfh;
  });
  return found;
}

void ApplyAttachedOrder(zebkit_view* view, WindowOptions::AttachedOrder order) {
  if (!view || !view->window())
    return;
  Window* window = view->window();
  if (window->options().attached_order == order)
    return;
  WindowOptions next = window->options();
  next.position_specified = false;
  next.attached_order = order;
  window->SetOptions(std::move(next));
  UpdateAttachedOrder(view);
}

bool ApplyLayout(zebkit_view* view,
                 const zebkit_embed_layout& layout,
                 char** error) {
  if (!ValidStructSize(layout.struct_size, sizeof(zebkit_embed_layout)))
    return SetError(error, "invalid zebkit_embed_layout.struct_size");
  if (layout.mask == 0)
    return true;

  // Surface (offscreen) views map bounds + scale to zebkit_view_set_size.
  if (zebkit_view_is_offscreen(view)) {
    if (layout.mask & (ZEBKIT_EMBED_LAYOUT_BOUNDS | ZEBKIT_EMBED_LAYOUT_SCALE)) {
      const bool has_bounds = (layout.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS) != 0;
      if (has_bounds && (layout.bounds.width <= 0 || layout.bounds.height <= 0))
        return SetError(error, "surface bounds width and height must be positive");
      const bool has_scale = (layout.mask & ZEBKIT_EMBED_LAYOUT_SCALE) != 0;
      if (has_scale && (!(layout.scale > 0.0f) || !std::isfinite(layout.scale)))
        return SetError(error, "surface scale must be positive");
      const int w = has_bounds ? layout.bounds.width : 0;
      const int h = has_bounds ? layout.bounds.height : 0;
      const float scale = has_scale ? layout.scale : 0.0f;
      if ((w > 0 && h > 0) || scale > 0.0f)
        zebkit_view_set_size(view, w, h, scale);
    }
    return true;
  }

  // Frame-slot embeds are laid out and clipped directly by the outer <iframe> CSS.
  if ((view->window() && view->window()->is_attached_as_inner()) ||
      FrameEmbeds().contains(view)) {
    return true;
  }

  const WindowOwner owner = ViewWindowOwner(view);
  if (owner == WindowOwner::kApplication) {
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS) {
      SetAttachedNativeBounds(view,
                              gfx::Rect(layout.bounds.x, layout.bounds.y,
                                        layout.bounds.width,
                                        layout.bounds.height));
    }
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_VISIBLE)
      SetAttachedNativeVisible(view, layout.visible);
    return true;
  }

  if (owner == WindowOwner::kView) {
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS) {
      SetAttachedBounds(view, gfx::Rect(layout.bounds.x, layout.bounds.y,
                                        layout.bounds.width,
                                        layout.bounds.height));
    }
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_CLIP) {
      gfx::Rect clip(layout.clip.x, layout.clip.y,
                     std::max(0, layout.clip.width),
                     std::max(0, layout.clip.height));
      SetAttachedClip(view, clip);
    }
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_CORNER_RADII) {
      SetAttachedCornerRadii(view, layout.corner_radii[0],
                             layout.corner_radii[1], layout.corner_radii[2],
                             layout.corner_radii[3]);
    }
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_Z_INDEX)
      SetAttachedZIndex(view, layout.z_index);
    if (layout.mask & ZEBKIT_EMBED_LAYOUT_VISIBLE)
      SetAttachedVisible(view, layout.visible);
    return true;
  }

  return SetError(error, "view is not embedded");
}

void CompleteFrameAttach(base::WeakPtr<zebkit_view> view_weak,
                         base::WeakPtr<zebkit_view> parent_weak,
                         std::string frame_name,
                         int cancel_id,
                         zebkit_embed_ready_fn on_ready,
                         void* user_data,
                         content::RenderFrameHost* prepared_rfh) {
  zebkit_view* view = view_weak.get();
  if (!view || !view->TakeCancel(cancel_id))
    return;

  auto fail = [&](const char* reason) {
    FrameEmbeds().erase(view);
    if (on_ready)
      on_ready(view, false, reason, user_data);
  };

  zebkit_view* parent = parent_weak.get();
  if (!parent || !parent->web_contents() || !view->window() ||
      !view->web_contents()) {
    fail("parent or child view closed before frame attach completed");
    return;
  }
  if (!prepared_rfh || !prepared_rfh->IsRenderFrameLive() ||
      content::WebContents::FromRenderFrameHost(prepared_rfh) !=
          parent->web_contents()) {
    fail("target iframe slot was removed or navigated before attach completed");
    return;
  }
  if (view->window()->is_attached_as_inner()) {
    fail("view is already attached to a frame slot");
    return;
  }
  // Ensure the child was not attached elsewhere while PrepareForInnerWebContentsAttach was pending.
  DetachView(view, /*restore=*/false);
  DetachViewNative(view, /*restore=*/false);

  std::unique_ptr<content::WebContents> inner =
      view->window()->TakeWebContentsForInnerAttach(frame_name);
  if (!inner) {
    fail("could not transfer WebContents ownership for frame attach");
    return;
  }

  content::WebContents* inner_raw = inner.get();
  parent->web_contents()->AttachInnerWebContents(
      std::move(inner), prepared_rfh, /*is_full_page=*/false);
  // Sync visibility from the outer container: views created hidden (or
  // detached from their shell widget) would otherwise stay Visibility::HIDDEN
  // and silently drop file choosers or external <select> popups.
  if (inner_raw) {
    inner_raw->UpdateWebContentsVisibility(
        parent->web_contents()->GetVisibility());
  }
  if (auto it = FrameEmbeds().find(view); it != FrameEmbeds().end())
    it->second.ready = true;
  if (on_ready)
    on_ready(view, true, nullptr, user_data);
}

}  // namespace

void ForgetEmbedView(const zebkit_view* view) {
  FrameEmbeds().erase(view);
}

bool CancelPendingFrameEmbed(zebkit_view* view, const char* reason) {
  auto it = FrameEmbeds().find(view);
  if (it == FrameEmbeds().end() || it->second.ready)
    return false;
  const int cancel_id = it->second.cancel_id;
  const zebkit_embed_ready_fn on_ready = it->second.on_ready;
  void* const user_data = it->second.user_data;
  if (view)
    view->TakeCancel(cancel_id);
  FrameEmbeds().erase(it);
  if (on_ready)
    on_ready(view, false, reason, user_data);
  return true;
}

}  // namespace zebkit

uint32_t zebkit_embed_capabilities(zebkit_embed_mode mode) {
  switch (mode) {
    case ZEBKIT_EMBED_FRAME:
      return ZEBKIT_EMBED_CAP_SUPPORTED | ZEBKIT_EMBED_CAP_DOM_COMPOSITING |
             ZEBKIT_EMBED_CAP_CLIP_ROUNDED;
    case ZEBKIT_EMBED_UNDERLAY:
    case ZEBKIT_EMBED_OVERLAY:
      return ZEBKIT_EMBED_CAP_SUPPORTED | ZEBKIT_EMBED_CAP_REPARENT |
             ZEBKIT_EMBED_CAP_CLIP_ROUNDED;
    case ZEBKIT_EMBED_NATIVE:
      if (zebkit_is_headless())
        return 0;
#if BUILDFLAG(IS_LINUX)
#if defined(ZEBKIT_X11)
#if BUILDFLAG(IS_OZONE)
      if (ui::OzonePlatform::IsInitialized() &&
          ui::OzonePlatform::GetPlatformNameForTest() != "x11") {
        return 0;
      }
#endif
      if (auto* linux_ui = ui::LinuxUiDelegate::GetInstance();
          linux_ui && linux_ui->GetBackend() == ui::LinuxUiBackend::kWayland) {
        return 0;
      }
#else
      return 0;
#endif
#elif !BUILDFLAG(IS_MAC) && !BUILDFLAG(IS_WIN)
      return 0;
#endif
      return ZEBKIT_EMBED_CAP_SUPPORTED | ZEBKIT_EMBED_CAP_REPARENT;
    case ZEBKIT_EMBED_SURFACE:
#if BUILDFLAG(IS_WIN)
      if (!zebkit_is_headless())
        return 0;
#elif BUILDFLAG(IS_LINUX)
      if (!zebkit_is_headless()) {
#if BUILDFLAG(IS_OZONE)
        if (ui::OzonePlatform::IsInitialized() &&
            ui::OzonePlatform::GetPlatformNameForTest() == "wayland") {
          return 0;
        }
#endif
        if (auto* linux_ui = ui::LinuxUiDelegate::GetInstance();
            linux_ui && linux_ui->GetBackend() == ui::LinuxUiBackend::kWayland) {
          return 0;
        }
      }
#endif
      return ZEBKIT_EMBED_CAP_SUPPORTED | ZEBKIT_EMBED_CAP_ZERO_COPY_GPU;
    case ZEBKIT_EMBED_NONE:
    default:
      return 0;
  }
}

bool zebkit_embed_attach(zebkit_view* view,
                         const zebkit_embed_target* target,
                         zebkit_embed_ready_fn on_ready,
                         void* user_data,
                         char** error) {
  using namespace zebkit;
  if (error)
    *error = nullptr;
  if (!LiveView(view) || !view->window() || !view->web_contents())
    return SetError(error, "a live view on the engine's thread");
  if (!target)
    return SetError(error, "target is required");
  if (!ValidStructSize(target->struct_size, sizeof(zebkit_embed_target)))
    return SetError(error, "invalid zebkit_embed_target.struct_size");
  if (!ValidStructSize(target->initial.struct_size,
                       sizeof(zebkit_embed_layout)))
    return SetError(error, "invalid zebkit_embed_target.initial.struct_size");

  switch (target->mode) {
    case ZEBKIT_EMBED_FRAME: {
      if (zebkit_view_is_offscreen(view))
        return SetError(error, "off-screen views cannot attach as a frame slot");
      if (view->window()->is_attached_as_inner())
        return SetError(error, "view is already attached to a frame slot");
      if (FrameEmbeds().contains(view))
        return SetError(error, "a frame attach is already in progress");
      zebkit_view* parent = target->parent;
      if (!LiveView(parent) || parent == view || !parent->web_contents())
        return SetError(error, "a distinct live parent view is required");
      if (IsDescendantWebContents(parent->web_contents(), view->web_contents()))
        return SetError(error, "cannot create a cyclic frame attachment");
      if (!target->frame_name || !target->frame_name[0])
        return SetError(error, "frame_name is required for ZEBKIT_EMBED_FRAME");

      const std::string frame_name(target->frame_name);
      if (HasPendingFrameForSlot(parent, frame_name))
        return SetError(error, "target iframe slot already has a pending frame attach");
      content::RenderFrameHost* rfh =
          FindChildFrameByName(parent, frame_name);
      if (!rfh)
        return SetError(error, "no live child iframe found with frame_name");
      for (content::WebContents* inner :
           parent->web_contents()->GetInnerWebContents()) {
        if (!inner)
          continue;
        Window* inner_win = Window::FromWebContents(inner);
        if (inner_win && inner_win->inner_frame_name() == frame_name &&
            inner->GetOuterWebContentsFrame() == rfh->GetParent()) {
          return SetError(error, "target iframe slot already hosts an embedded view");
        }
      }

      // Detach from any previous underlay/overlay/native host first.
      DetachView(view, /*restore=*/false);
      DetachViewNative(view, /*restore=*/false);

      base::WeakPtr<zebkit_view> view_weak = view->GetWeakPtr();
      int cancel_id = view->AddCancel(base::BindOnce(
          [](zebkit_view* raw_view, zebkit_embed_ready_fn cb, void* ud) {
            FrameEmbeds().erase(raw_view);
            if (cb)
              cb(raw_view, false, "the view was closed before attach completed",
                 ud);
          },
          view, on_ready, user_data));

      FrameEmbeds()[view] = FrameEmbedEntry{
          parent->GetWeakPtr(), frame_name, false, cancel_id, on_ready, user_data};

      rfh->PrepareForInnerWebContentsAttach(
          mojo::WrapCallbackWithDefaultInvokeIfNotRun(
              base::BindOnce(&CompleteFrameAttach, view_weak,
                             parent->GetWeakPtr(), frame_name, cancel_id,
                             on_ready, user_data),
              static_cast<content::RenderFrameHost*>(nullptr)));
      return true;
    }

    case ZEBKIT_EMBED_UNDERLAY:
    case ZEBKIT_EMBED_OVERLAY: {
      if (zebkit_view_is_offscreen(view))
        return SetError(error, "off-screen views cannot attach to a window");
      if (view->window()->is_attached_as_inner())
        return SetError(error, "a frame-embedded view cannot be reparented");
      zebkit_view* parent = target->parent;
      if (!LiveView(parent) || parent == view || !parent->window() ||
          !parent->web_contents()) {
        return SetError(error, "a distinct live parent view is required");
      }
      if (zebkit_view_is_offscreen(parent) ||
          parent->window()->is_attached_as_inner()) {
        return SetError(error, "parent cannot host attached views");
      }
      CancelPendingFrameEmbed(view, "superseded by another embed attach");
      if (!LiveView(view) || !LiveView(parent) || !view->window() ||
          !view->web_contents() || !parent->window() ||
          !parent->web_contents()) {
        return SetError(error, "view closed during cancel callback");
      }
      const auto previous_order = view->window()->options().attached_order;
      const auto order = (target->mode == ZEBKIT_EMBED_UNDERLAY)
                             ? WindowOptions::AttachedOrder::kBelow
                             : WindowOptions::AttachedOrder::kAbove;
      ApplyAttachedOrder(view, order);
      const gfx::Rect bounds =
          (target->initial.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS)
              ? gfx::Rect(target->initial.bounds.x, target->initial.bounds.y,
                          std::max(1, target->initial.bounds.width),
                          std::max(1, target->initial.bounds.height))
              : gfx::Rect(0, 0, 1, 1);
      if (!AttachView(view, parent, bounds)) {
        ApplyAttachedOrder(view, previous_order);
        return SetError(error, "parent has no window to attach into");
      }
      if (target->initial.mask != 0 &&
          !ApplyLayout(view, target->initial, error)) {
        DetachView(view, /*restore=*/false);
        ApplyAttachedOrder(view, previous_order);
        return false;
      }
      if (on_ready)
        on_ready(view, true, nullptr, user_data);
      return true;
    }

    case ZEBKIT_EMBED_NATIVE: {
      if (zebkit_view_is_offscreen(view))
        return SetError(error, "off-screen views cannot attach natively");
      if (view->window()->is_attached_as_inner())
        return SetError(error, "a frame-embedded view cannot be reparented");
      if (!target->native_parent)
        return SetError(error, "native_parent is required for ZEBKIT_EMBED_NATIVE");
      if ((target->initial.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS) &&
          (target->initial.bounds.width <= 0 ||
           target->initial.bounds.height <= 0)) {
        return SetError(error, "native bounds width and height must be positive");
      }
      CancelPendingFrameEmbed(view, "superseded by another embed attach");
      if (!LiveView(view) || !view->window() || !view->web_contents())
        return SetError(error, "view closed during cancel callback");
      const gfx::Rect bounds =
          (target->initial.mask & ZEBKIT_EMBED_LAYOUT_BOUNDS)
              ? gfx::Rect(target->initial.bounds.x, target->initial.bounds.y,
                          target->initial.bounds.width,
                          target->initial.bounds.height)
              : gfx::Rect(0, 0, 1, 1);
      std::string message;
      if (!AttachViewNative(view, target->native_parent, bounds, &message))
        return SetError(error, message);
      if (target->initial.mask != 0 &&
          !ApplyLayout(view, target->initial, error)) {
        DetachViewNative(view, /*restore=*/false);
        return false;
      }
      if (on_ready)
        on_ready(view, true, nullptr, user_data);
      return true;
    }

    case ZEBKIT_EMBED_SURFACE: {
      if (!zebkit_view_is_offscreen(view)) {
        return SetError(
            error,
            "ZEBKIT_EMBED_SURFACE requires a view created with "
            "zebkit_view_new_offscreen*()");
      }
      if (target->initial.mask != 0 &&
          !ApplyLayout(view, target->initial, error))
        return false;
      if (on_ready)
        on_ready(view, true, nullptr, user_data);
      return true;
    }

    case ZEBKIT_EMBED_NONE:
    default:
      return SetError(error, "unsupported embed mode");
  }
}

bool zebkit_embed_detach(zebkit_view* view, bool restore_window, char** error) {
  using namespace zebkit;
  if (error)
    *error = nullptr;
  if (!LiveView(view) || !view->window())
    return SetError(error, "a live view on the engine's thread");

  if (view->window()->is_attached_as_inner()) {
    if (restore_window) {
      return SetError(
          error,
          "ZEBKIT_EMBED_FRAME views cannot restore into a standalone window");
    }
    FrameEmbeds().erase(view);
    view->Close();
    return true;
  }

  if (CancelPendingFrameEmbed(view, "detached before frame attach completed"))
    return true;

  const WindowOwner owner = ViewWindowOwner(view);
  if (owner == WindowOwner::kView) {
    DetachView(view, restore_window);
    return true;
  }
  if (owner == WindowOwner::kApplication) {
    if (!DetachViewNative(view, restore_window))
      return SetError(error, "failed to detach native view");
    return true;
  }
  return SetError(error, "view is not embedded");
}

bool zebkit_embed_update(zebkit_view* view,
                         const zebkit_embed_layout* layout,
                         char** error) {
  using namespace zebkit;
  if (error)
    *error = nullptr;
  if (!LiveView(view) || !view->window())
    return SetError(error, "a live view on the engine's thread");
  if (!layout)
    return SetError(error, "layout is required");
  return ApplyLayout(view, *layout, error);
}

bool zebkit_embed_set_hit_exclusions(zebkit_view* parent,
                                     const zebkit_rect* rects,
                                     size_t count,
                                     char** error) {
  using namespace zebkit;
  if (error)
    *error = nullptr;
  if (!LiveView(parent) || !parent->window())
    return SetError(error, "a live parent view on the engine's thread");
  if (count > 1024)
    return SetError(error, "at most 1024 hit exclusion rectangles are allowed");
  if (count > 0 && !rects)
    return SetError(error, "rects is NULL with non-zero count");

  std::vector<gfx::Rect> regions;
  regions.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const zebkit_rect& r = UNSAFE_BUFFERS(rects[i]);
    if (r.width > 0 && r.height > 0)
      regions.emplace_back(r.x, r.y, r.width, r.height);
  }
  parent->window()->SetOverlayRegions(std::move(regions));
  return true;
}

void zebkit_embed_begin_batch(zebkit_view* parent) {
  using namespace zebkit;
  if (!LiveView(parent))
    return;
  BeginAttachedBatch(parent);
}

void zebkit_embed_end_batch(zebkit_view* parent) {
  using namespace zebkit;
  if (!LiveView(parent))
    return;
  EndAttachedBatch(parent);
}

bool zebkit_embed_get_state(zebkit_view* view, zebkit_embed_state* out) {
  using namespace zebkit;
  if (!LiveView(view) || !out)
    return false;
  if (!ValidStructSize(out->struct_size, sizeof(zebkit_embed_state)))
    return false;

  zebkit_embed_mode mode = ZEBKIT_EMBED_NONE;
  bool attached = false;
  bool ready = false;

  if (zebkit_view_is_offscreen(view)) {
    mode = ZEBKIT_EMBED_SURFACE;
    attached = true;
    ready = true;
  } else if (view->window() && view->window()->is_attached_as_inner()) {
    mode = ZEBKIT_EMBED_FRAME;
    attached = true;
    ready = true;
  } else if (auto it = FrameEmbeds().find(view); it != FrameEmbeds().end()) {
    mode = ZEBKIT_EMBED_FRAME;
    attached = true;
    ready = it->second.ready;
  } else {
    const WindowOwner owner = ViewWindowOwner(view);
    if (owner == WindowOwner::kView) {
      mode = IsAttachedViewBelow(view) ? ZEBKIT_EMBED_UNDERLAY
                                       : ZEBKIT_EMBED_OVERLAY;
      attached = true;
      ready = true;
    } else if (owner == WindowOwner::kApplication) {
      mode = ZEBKIT_EMBED_NATIVE;
      attached = true;
      ready = true;
    }
  }

  out->struct_size = sizeof(zebkit_embed_state);
  out->mode = mode;
  out->attached = attached;
  out->ready = ready;
  out->capabilities = zebkit_embed_capabilities(mode);
  return true;
}
