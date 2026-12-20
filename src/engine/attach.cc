// zebkit_view_attach() on views (Linux): the view's page in a WebView of
// its own, over the parent's page in the parent's window, placed by bounds
// rather than by the window's layout. zebkit_view_attach_native() on X11: the
// view's whole window becomes a child of the application's, as on Windows with
// an HWND. engine_mac.mm has macOS's.

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/task/single_thread_task_runner.h"
#include "build/build_config.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "third_party/skia/include/core/SkColor.h"
#include "ui/aura/window.h"
#include "ui/aura/window_targeter.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/events/event.h"
#include "ui/base/mojom/ui_base_types.mojom-shared.h"
#include "ui/gfx/geometry/rounded_corners_f.h"
#include "zebkit/engine/window.h"
#include "ui/views/controls/native/native_view_host.h"
#include "ui/views/controls/webview/web_contents_set_background_color.h"
#include "ui/views/controls/webview/webview.h"
#include "ui/views/view_class_properties.h"
#include "ui/views/view_targeter.h"
#include "ui/views/view_targeter_delegate.h"
#include "ui/views/view_tracker.h"
#include "ui/views/widget/widget.h"
#include "ui/views/widget/widget_delegate.h"
#include "ui/views/window/dialog_delegate.h"
#include "ui/views/window/non_client_view.h"
#if BUILDFLAG(IS_LINUX)
#include "ui/aura/window_tree_host.h"
#include "ui/linux/linux_ui_delegate.h"
#endif
#include "zebkit/engine/attached_views.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/view.h"

#if defined(ZEBKIT_X11)
#include "ui/aura/window.h"
#include "ui/aura/window_tree_host_platform.h"
#include "ui/gfx/x/connection.h"
#include "ui/gfx/x/event.h"
#include "ui/gfx/x/event_observer.h"
#include "ui/gfx/x/xinput.h"
#include "ui/gfx/x/xproto.h"
#include "ui/platform_window/extensions/x11_extension.h"
#include "ui/platform_window/platform_window.h"
#endif

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include "ui/aura/window.h"
#include "ui/aura/window_tree_host.h"
#include "ui/base/win/hwnd_subclass.h"
#endif

namespace zebkit {

namespace {

struct Attached {
  base::WeakPtr<zebkit_view> parent;
  // The WebView in the parent's window; it goes with that window.
  std::unique_ptr<views::ViewTracker> host;
  // The view's own window's WebView, emptied while the page is elsewhere.
  std::unique_ptr<views::ViewTracker> own;
  // True when attached underneath the parent's page (attachedOrder: "below").
  bool below = false;
  gfx::Rect clip;
  int32_t z_index = 0;
  uint64_t order_seq = 0;
};

uint64_t g_next_order_seq = 0;

std::map<const zebkit_view*, Attached>& AttachedViews() {
  return AttachedViewsOf<Attached>();
}

struct ParentUnderlayState {
  bool view_targeter = false;
  bool aura_targeter = false;
};

std::map<const zebkit_view*, ParentUnderlayState>& ParentUnderlayStates() {
  static base::NoDestructor<std::map<const zebkit_view*, ParentUnderlayState>>
      states;
  return *states;
}

SkColor SafeRwhvColor(SkColor color) {
  return SkColorGetA(color) == SK_AlphaOPAQUE ? color : SK_ColorTRANSPARENT;
}

struct BatchState {
  int depth = 0;
  bool needs_reorder = false;
};

std::map<const zebkit_view*, BatchState>& BatchStates() {
  static base::NoDestructor<std::map<const zebkit_view*, BatchState>> states;
  return *states;
}

views::Widget* WidgetOf(zebkit_view* view) {
  Window* window = view ? view->window() : nullptr;
  return window ? views::Widget::GetWidgetForNativeWindow(window->native_window())
                : nullptr;
}

views::View* ContentsContainerOf(views::Widget* widget) {
  if (!widget)
    return nullptr;
  if (widget->widget_delegate()) {
    if (views::View* contents = widget->widget_delegate()->GetContentsView())
      return contents;
  }
  return widget->GetContentsView();
}

void ReorderParentIfReady(zebkit_view* parent) {
  if (!parent)
    return;
  auto it = BatchStates().find(parent);
  if (it != BatchStates().end() && it->second.depth > 0) {
    it->second.needs_reorder = true;
    return;
  }
  if (views::Widget* widget = WidgetOf(parent))
    widget->ReorderNativeViews();
}

// The WebView in @view's tree that shows @contents.
views::WebView* WebViewShowing(views::View* view,
                               content::WebContents* contents) {
  if (views::WebView* web_view = views::AsViewClass<views::WebView>(view)) {
    if (web_view->web_contents() == contents)
      return web_view;
  }
  for (views::View* child : view->children()) {
    if (views::WebView* found = WebViewShowing(child, contents))
      return found;
  }
  return nullptr;
}

// Whether @point (in @parent's content DIPs) should pass through @parent's
// transparent WebView to a visible attached-below guest view underneath.
bool ShouldPassThroughToUnderlay(zebkit_view* parent, const gfx::Point& point) {
  if (!parent || !parent->window())
    return false;
  for (const gfx::Rect& overlay : parent->window()->options().overlay_regions) {
    if (overlay.Contains(point))
      return false;
  }
  for (const auto& [child, entry] : AttachedViews()) {
    if (!entry.below || entry.parent.get() != parent)
      continue;
    views::View* host = entry.host ? entry.host->view() : nullptr;
    if (!host || !host->GetVisible())
      continue;
    gfx::Rect active = host->bounds();
    if (!entry.clip.IsEmpty()) {
      gfx::Rect clipped(active.x() + entry.clip.x(),
                        active.y() + entry.clip.y(),
                        entry.clip.width(), entry.clip.height());
      active.Intersect(clipped);
    }
    if (active.Contains(point))
      return true;
  }
  return false;
}

// Installed on a parent WebView's Aura container window when it hosts at least
// one attached-below view: events over a visible underlay guest (and outside
// overlayRegions) skip the parent subtree and land directly on the guest.
class UnderlayPassThroughTargeter : public aura::WindowTargeter {
 public:
  explicit UnderlayPassThroughTargeter(base::WeakPtr<zebkit_view> parent)
      : parent_(std::move(parent)) {}

  bool SubtreeShouldBeExploredForEvent(aura::Window* window,
                                       const ui::LocatedEvent& event) override {
    if (!aura::WindowTargeter::SubtreeShouldBeExploredForEvent(window, event))
      return false;
    if (!parent_)
      return true;
    const gfx::Point point = ConvertEventLocationToWindowCoordinates(window, event);
    return !ShouldPassThroughToUnderlay(parent_.get(), point);
  }

 private:
  base::WeakPtr<zebkit_view> parent_;
};

// Installed on the parent views::WebView itself so Widget::ShouldDescendIntoChildForEventHandling
// (which queries RootView::GetEventHandlerForPoint) also treats transparent
// underlay holes as non-intersecting and allows Aura to descend into the
// attached-below guest WebView underneath.
class UnderlayViewTargeterDelegate : public views::ViewTargeterDelegate {
 public:
  explicit UnderlayViewTargeterDelegate(base::WeakPtr<zebkit_view> parent)
      : parent_(std::move(parent)) {}

  bool DoesIntersectRect(const views::View* target,
                         const gfx::Rect& rect) const override {
    if (!views::ViewTargeterDelegate::DoesIntersectRect(target, rect))
      return false;
    if (!parent_)
      return true;
    gfx::Point point = rect.CenterPoint();
    if (target->parent())
      views::View::ConvertPointToTarget(target, target->parent(), &point);
    return !ShouldPassThroughToUnderlay(parent_.get(), point);
  }

 private:
  base::WeakPtr<zebkit_view> parent_;
};

// Makes @parent's WebContents transparent and installs the hit-test pass-through
// targeters on its Aura container and views::WebView so kBelow attached views
// shine through and receive native input directly.
void EnsureParentUnderlay(zebkit_view* parent, views::View* contents) {
  if (!parent || !parent->web_contents())
    return;
  parent->web_contents()->SetPageBaseBackgroundColor(SK_ColorTRANSPARENT);
  parent->web_contents()->RemoveUserData(
      views::WebContentsSetBackgroundColor::UserDataKey());
  views::WebContentsSetBackgroundColor::CreateForWebContentsWithColor(
      parent->web_contents(), SK_ColorTRANSPARENT);
  if (content::RenderWidgetHostView* rwhv =
          parent->web_contents()->GetRenderWidgetHostView()) {
    rwhv->SetBackgroundColor(SK_ColorTRANSPARENT);
  }
  views::WebView* parent_web_view =
      WebViewShowing(contents, parent->web_contents());
  if (!parent_web_view || !parent_web_view->holder())
    return;
  ParentUnderlayState& state = ParentUnderlayStates()[parent];
  if (!parent_web_view->targeter()) {
    parent_web_view->SetEventTargeter(std::make_unique<views::ViewTargeter>(
        std::make_unique<UnderlayViewTargeterDelegate>(parent->GetWeakPtr())));
    state.view_targeter = true;
  }
  aura::Window* container = parent_web_view->holder()->GetNativeViewContainer();
  if (container && !container->targeter()) {
    container->SetEventTargeter(
        std::make_unique<UnderlayPassThroughTargeter>(parent->GetWeakPtr()));
    state.aura_targeter = true;
  }
}

void RestoreParentUnderlayIfNone(zebkit_view* parent) {
  if (!parent)
    return;
  if (!parent->window() || !parent->web_contents()) {
    ParentUnderlayStates().erase(parent);
    return;
  }
  if (HasAttachedBelowWindow(parent->window()))
    return;

  views::Widget* widget = WidgetOf(parent);
  views::View* contents = ContentsContainerOf(widget);
  const std::optional<SkColor>& opt_bg = parent->window()->options().background;
  parent->web_contents()->SetPageBaseBackgroundColor(opt_bg);
  const SkColor color = opt_bg.value_or(
      (widget && widget->GetColorProvider())
          ? widget->GetColorProvider()->GetColor(ui::kColorWindowBackground)
          : SK_ColorWHITE);
  const SkColor rwhv_color = SafeRwhvColor(color);
  parent->web_contents()->RemoveUserData(
      views::WebContentsSetBackgroundColor::UserDataKey());
  views::WebContentsSetBackgroundColor::CreateForWebContentsWithColor(
      parent->web_contents(), rwhv_color);
  if (content::RenderWidgetHostView* rwhv =
          parent->web_contents()->GetRenderWidgetHostView()) {
    rwhv->SetBackgroundColor(rwhv_color);
  }
  if (auto state_it = ParentUnderlayStates().find(parent);
      state_it != ParentUnderlayStates().end()) {
    if (contents) {
      if (views::WebView* parent_web_view =
              WebViewShowing(contents, parent->web_contents())) {
        if (state_it->second.view_targeter)
          parent_web_view->SetEventTargeter(nullptr);
        if (state_it->second.aura_targeter && parent_web_view->holder()) {
          if (aura::Window* container =
                  parent_web_view->holder()->GetNativeViewContainer()) {
            container->SetEventTargeter(nullptr);
          }
        }
      }
    }
    ParentUnderlayStates().erase(state_it);
  }
}

void RestackParentChildren(zebkit_view* parent) {
  if (!parent || !parent->web_contents())
    return;
  views::Widget* parent_widget = WidgetOf(parent);
  views::View* contents = ContentsContainerOf(parent_widget);
  if (!contents)
    return;
  views::WebView* parent_web_view =
      WebViewShowing(contents, parent->web_contents());

  std::vector<const Attached*> below_entries;
  std::vector<const Attached*> above_entries;
  for (const auto& [child, entry] : AttachedViews()) {
    if (entry.parent.get() != parent || !entry.host || !entry.host->view() ||
        entry.host->view()->parent() != contents) {
      continue;
    }
    if (entry.below)
      below_entries.push_back(&entry);
    else
      above_entries.push_back(&entry);
  }

  auto by_order = [](const Attached* a, const Attached* b) {
    if (a->z_index != b->z_index)
      return a->z_index < b->z_index;
    return a->order_seq < b->order_seq;
  };
  std::sort(below_entries.begin(), below_entries.end(), by_order);
  std::sort(above_entries.begin(), above_entries.end(), by_order);

  size_t index = 0;
  for (const Attached* entry : below_entries)
    contents->ReorderChildView(entry->host->view(), index++);
  if (parent_web_view && parent_web_view->parent() == contents)
    contents->ReorderChildView(parent_web_view, index++);
  for (const Attached* entry : above_entries)
    contents->ReorderChildView(entry->host->view(), index++);
  ReorderParentIfReady(parent);
}

}  // namespace

bool HasAttachedBelowWindow(const Window* window) {
  if (!window)
    return false;
  for (const auto& [child, entry] : AttachedViews()) {
    if (entry.below && entry.parent && entry.parent->window() == window)
      return true;
  }
  return false;
}

void UpdateAttachedOrder(zebkit_view* view) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.parent || !it->second.host->view())
    return;
  const bool below = view->window() &&
                     view->window()->options().attached_order ==
                         WindowOptions::AttachedOrder::kBelow;
  if (it->second.below == below)
    return;
  views::View* host = it->second.host->view();
  views::View* contents = host->parent();
  if (!contents)
    return;
  zebkit_view* parent = it->second.parent.get();
  it->second.below = below;
  it->second.order_seq = ++g_next_order_seq;
  RestackParentChildren(parent);
  if (below)
    EnsureParentUnderlay(parent, contents);
  else
    RestoreParentUnderlayIfNone(parent);
}

bool SetAttachedClip(zebkit_view* view, const gfx::Rect& clip) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.host || !it->second.host->view())
    return false;
  auto* web_view = static_cast<views::WebView*>(it->second.host->view());
  if (!web_view->holder())
    return false;
  it->second.clip = clip;
  web_view->holder()->SetNativeViewClipRect(clip);
  return true;
}

bool SetAttachedCornerRadii(zebkit_view* view,
                            float tl,
                            float tr,
                            float br,
                            float bl) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.host || !it->second.host->view())
    return false;
  auto* web_view = static_cast<views::WebView*>(it->second.host->view());
  if (!web_view->holder())
    return false;
  web_view->holder()->SetNativeViewCornerRadii(
      gfx::RoundedCornersF(tl, tr, br, bl));
  return true;
}

bool SetAttachedZIndex(zebkit_view* view, int32_t z_index) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.parent)
    return false;
  it->second.z_index = z_index;
  it->second.order_seq = ++g_next_order_seq;
  RestackParentChildren(it->second.parent.get());
  return true;
}

void BeginAttachedBatch(zebkit_view* parent) {
  if (!parent)
    return;
  BatchStates()[parent].depth += 1;
}

void EndAttachedBatch(zebkit_view* parent) {
  if (!parent)
    return;
  auto it = BatchStates().find(parent);
  if (it == BatchStates().end())
    return;
  if (it->second.depth > 0)
    it->second.depth -= 1;
  if (it->second.depth == 0) {
    const bool reorder = it->second.needs_reorder;
    BatchStates().erase(it);
    if (reorder) {
      if (views::Widget* widget = WidgetOf(parent))
        widget->ReorderNativeViews();
    }
  }
}

void ForgetAttachedBatch(const zebkit_view* parent) {
  if (!parent)
    return;
  BatchStates().erase(parent);
  ParentUnderlayStates().erase(parent);
}

bool IsAttachedViewBelow(const zebkit_view* view) {
  auto it = AttachedViews().find(view);
  return it != AttachedViews().end() && it->second.below;
}

bool AttachView(zebkit_view* view, zebkit_view* parent, const gfx::Rect& bounds) {
  if (!view || !parent || view == parent || !view->web_contents() ||
      !parent->web_contents() || !view->window() || !parent->window()) {
    return false;
  }
  if (view->offscreen_view_ || parent->offscreen_view_ ||
      view->window()->is_attached_as_inner() ||
      parent->window()->is_attached_as_inner() ||
      AttachedViews().contains(parent)) {
    return false;
  }
  views::Widget* parent_widget = WidgetOf(parent);
  views::View* contents = ContentsContainerOf(parent_widget);
  if (!contents)
    return false;
  DetachViewNative(view, /*restore=*/false);
  // Moved from one parent to another: its own window's WebView stays empty.
  std::unique_ptr<views::ViewTracker> own_web_view;
  if (auto it = AttachedViews().find(view); it != AttachedViews().end())
    own_web_view = std::move(it->second.own);
  DetachView(view, /*restore=*/false);
  // Out of its own window's WebView first: a page's window has one parent.
  views::Widget* own = WidgetOf(view);
  if (!own_web_view && own && own->GetRootView()) {
    if (views::WebView* old =
            WebViewShowing(own->GetRootView(), view->web_contents())) {
      old->SetWebContents(nullptr);
      own_web_view = std::make_unique<views::ViewTracker>(old);
    }
  }
  const bool below = view->window()->options().attached_order ==
                     WindowOptions::AttachedOrder::kBelow;
  auto host = std::make_unique<views::WebView>(
      view->web_contents()->GetBrowserContext());
  // Placed by bounds, whatever the window's layout does.
  host->SetProperty(views::kViewIgnoredByLayoutKey, true);
  views::WebView* added = below
                              ? contents->AddChildViewAt(std::move(host), 0)
                              : contents->AddChildView(std::move(host));
  added->SetWebContents(view->web_contents());
  added->SetBoundsRect(bounds);
  if (own)
    own->Hide();
  Attached& attached = AttachedViews()[view];
  attached.parent = parent->GetWeakPtr();
  attached.host = std::make_unique<views::ViewTracker>(added);
  attached.own = std::move(own_web_view);
  attached.below = below;
  attached.clip = gfx::Rect();
  attached.z_index = 0;
  attached.order_seq = ++g_next_order_seq;
  RestackParentChildren(parent);
  if (below)
    EnsureParentUnderlay(parent, contents);
  return true;
}

void SetAttachedBounds(zebkit_view* view, const gfx::Rect& bounds) {
  auto it = AttachedViews().find(view);
  if (it != AttachedViews().end() && it->second.parent && it->second.host->view())
    it->second.host->view()->SetBoundsRect(bounds);
}

void SetAttachedVisible(zebkit_view* view, bool visible) {
  auto it = AttachedViews().find(view);
  if (it != AttachedViews().end() && it->second.parent && it->second.host->view()) {
    it->second.host->view()->SetVisible(visible);
    if (visible && it->second.below)
      RestackParentChildren(it->second.parent.get());
  }
}

void DetachView(zebkit_view* view, bool restore) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end())
    return;
  base::WeakPtr<zebkit_view> old_parent = it->second.parent;
  const bool was_below = it->second.below;
  // The host is gone already when its parent's window closed first.
  if (views::View* host = it->second.host->view()) {
    auto* web_view = static_cast<views::WebView*>(host);
    if (web_view->holder()) {
      web_view->holder()->SetNativeViewClipRect(gfx::Rect());
      web_view->holder()->SetNativeViewCornerRadii(gfx::RoundedCornersF());
    }
    web_view->SetWebContents(nullptr);
    if (host->parent())
      host->parent()->RemoveChildViewT(host);
  }
  views::View* own = it->second.own ? it->second.own->view() : nullptr;
  AttachedViews().erase(it);
  if (was_below && old_parent)
    RestoreParentUnderlayIfNone(old_parent.get());
  // Restore WebContents back into its own window's WebView whenever the view
  // is still alive so future AttachView/AttachViewNative/Show calls work.
  if (own && view->web_contents()) {
    static_cast<views::WebView*>(own)->SetWebContents(view->web_contents());
    if (views::Widget* widget = own->GetWidget()) {
      if (restore && !widget->IsVisible())
        widget->ShowInactive();
      else if (!restore && widget->IsVisible())
        widget->Hide();
    }
  }
}

void CloseViewsAttachedTo(zebkit_view* parent) {
  CloseAttachedViewsOf<Attached>(parent, [](const Attached&) { return true; });
}

#if defined(ZEBKIT_X11)

namespace {

// A window manager that framed the window before it was attached puts it back
// in the root as it lets it go, and that can arrive after the attachment.
constexpr int kMaxRestores = 5;

struct NativeAttached {
  base::WeakPtr<zebkit_view> view;
  x11::Window window = x11::Window::None;
  x11::Window parent = x11::Window::None;
  gfx::Rect bounds;
  int restores = 0;
};

ui::X11Extension* X11ExtensionOf(views::Widget* widget) {
  auto* host = widget ? aura::WindowTreeHostPlatform::GetHostForWindow(
                            widget->GetNativeWindow())
                      : nullptr;
  return host && host->platform_window()
             ? ui::GetX11Extension(*host->platform_window())
             : nullptr;
}

x11::Future<void> Reparent(x11::Connection* connection,
                           const NativeAttached& attached) {
  return connection->ReparentWindow({attached.window, attached.parent,
                                     static_cast<int16_t>(attached.bounds.x()),
                                     static_cast<int16_t>(attached.bounds.y())});
}

void Configure(x11::Connection* connection, const NativeAttached& attached) {
  x11::ConfigureWindowRequest configure{.window = attached.window};
  configure.x = attached.bounds.x();
  configure.y = attached.bounds.y();
  configure.width = attached.bounds.width();
  configure.height = attached.bounds.height();
  configure.border_width = 0;
  connection->ConfigureWindow(configure);
}

// What X tells of the attached windows. Their geometry is not here: Chromium's
// x11::GeometryCache follows the window and every ancestor, so the Aura root's
// bounds, which are in the screen's coordinates, follow without being told.
class NativeWindows : public x11::EventObserver {
 public:
  std::map<const zebkit_view*, NativeAttached> attached;

  void Add(const zebkit_view* view, const NativeAttached& entry) {
    if (attached.empty())
      x11::Connection::Get()->AddEventObserver(this);
    attached[view] = entry;
  }

  void Remove(const zebkit_view* view) {
    if (attached.erase(view) && attached.empty())
      x11::Connection::Get()->RemoveEventObserver(this);
  }

  void OnEvent(const x11::Event& event) override {
    if (auto* reparent = event.As<x11::ReparentNotifyEvent>()) {
      for (auto& [view, entry] : attached) {
        if (entry.window != reparent->window || entry.parent == reparent->parent)
          continue;
        if (entry.restores++ < kMaxRestores) {
          Reparent(x11::Connection::Get(), entry).IgnoreError();
          Configure(x11::Connection::Get(), entry);
        }
        return;
      }
    } else if (auto* destroy = event.As<x11::DestroyNotifyEvent>()) {
      for (auto it = attached.begin(); it != attached.end(); ++it) {
        if (it->second.window != destroy->window)
          continue;
        // The parent's end took the window with it, as for a view attached in
        // another view's window. Not now: this is inside the event's dispatch.
        CloseSoon(it->second.view);
        Remove(it->first);
        return;
      }
    } else if (auto* device = event.As<x11::Input::DeviceEvent>()) {
      if (device->opcode == x11::Input::DeviceEvent::ButtonPress)
        Pressed(device->event, device->time);
    } else if (auto* button = event.As<x11::ButtonEvent>()) {
      if (button->opcode == x11::ButtonEvent::Press)
        Pressed(button->event, button->time);
    }
  }

 private:
  // A window of the application's has the keyboard; a click takes it, as a
  // click in a toolkit's own child window does. A window manager only gives
  // it to the top-level window.
  void Pressed(x11::Window window, x11::Time time) {
    for (const auto& [view, entry] : attached) {
      if (entry.window == window) {
        x11::Connection::Get()
            ->SetInputFocus({x11::InputFocus::Parent, window, time})
            .IgnoreError();
        return;
      }
    }
  }
};

NativeWindows& Natives() {
  static base::NoDestructor<NativeWindows> windows;
  return *windows;
}

NativeAttached* NativeOf(const zebkit_view* view) {
  auto it = Natives().attached.find(view);
  return it == Natives().attached.end() ? nullptr : &it->second;
}

// The top-level window of a window (NativeWindowForView()): the child of the
// root it is in, or before that the client window a window manager manages,
// the one with WM_STATE (its frame, the next window up, is the manager's).
// Found with a round trip a level, then kept until X tells that a window on
// the way changed its parent, its WM_STATE or went, attached or not. Those
// events reach the engine without asking: Chromium's x11::GeometryCache
// selects StructureNotify on every X11Window's window and on each of its
// ancestors, and X11Window PropertyChange on its own. So only the engine's
// own windows are kept (@cache): an application's window a view was
// attached to is told about only while the view's window is in it, and
// after a detach it could move to another top-level window or go without a
// word; its walk is made each time.
class TopLevels : public x11::EventObserver {
 public:
  x11::Window Find(x11::Window start, bool cache) {
    if (auto it = found_.find(start); it != found_.end())
      return it->second.top;
    auto* connection = x11::Connection::Get();
    if (wm_state_ == x11::Atom::None)
      wm_state_ = connection->GetAtom("WM_STATE");
    Entry entry;
    x11::Window window = start;
    for (int depth = 0; depth < 64; ++depth) {
      entry.chain.push_back(window);
      uint32_t state = 0;
      if (connection->GetPropertyAs(window, wm_state_, &state))
        break;
      auto tree = connection->QueryTree({window}).Sync();
      if (!tree || tree->parent == tree->root || tree->parent == x11::Window::None)
        break;
      window = tree->parent;
    }
    entry.top = window;
    if (!cache)
      return window;
    // A bound for windows that went without telling (another screen's).
    if (found_.size() >= 256)
      found_.clear();
    if (!observing_) {
      connection->AddEventObserver(this);
      observing_ = true;
    }
    found_[start] = std::move(entry);
    return window;
  }

  void OnEvent(const x11::Event& event) override {
    x11::Window changed = x11::Window::None;
    if (auto* reparent = event.As<x11::ReparentNotifyEvent>())
      changed = reparent->window;
    else if (auto* destroy = event.As<x11::DestroyNotifyEvent>())
      changed = destroy->window;
    else if (auto* property = event.As<x11::PropertyNotifyEvent>();
             property && property->atom == wm_state_)
      changed = property->window;
    if (changed == x11::Window::None)
      return;
    const size_t before = found_.size();
    std::erase_if(found_, [changed](const auto& item) {
      return std::ranges::find(item.second.chain, changed) != item.second.chain.end();
    });
    if (before && found_.empty() && observing_) {
      x11::Connection::Get()->RemoveEventObserver(this);
      observing_ = false;
    }
  }

 private:
  struct Entry {
    x11::Window top = x11::Window::None;
    // The windows looked at, @top's included.
    std::vector<x11::Window> chain;
  };
  std::map<x11::Window, Entry> found_;
  x11::Atom wm_state_ = x11::Atom::None;
  // Added as the connection's event observer.
  bool observing_ = false;
};

TopLevels& TopLevelWindows() {
  static base::NoDestructor<TopLevels> windows;
  return *windows;
}

}  // namespace

bool AttachViewNative(zebkit_view* view,
                      uintptr_t native_parent,
                      const gfx::Rect& bounds,
                      std::string* error) {
  views::Widget* widget = WidgetOf(view);
  ui::X11Extension* extension = X11ExtensionOf(widget);
  if (!extension) {
    *error = zebkit_is_headless()
                 ? "the engine runs headless and the view has no window to "
                   "parent; draw the page in your window with off-screen views "
                   "(<zebkit/offscreen.h>)"
                 : "a Wayland client cannot put its window in another's; draw "
                   "the page in your window with off-screen views "
                   "(<zebkit/offscreen.h>)";
    return false;
  }
  constexpr int kMaxCoordinate = std::numeric_limits<int16_t>::max();
  constexpr int kMinCoordinate = std::numeric_limits<int16_t>::min();
  if (bounds.width() <= 0 || bounds.height() <= 0 ||
      bounds.width() > kMaxCoordinate || bounds.height() > kMaxCoordinate ||
      bounds.x() < kMinCoordinate || bounds.x() > kMaxCoordinate ||
      bounds.y() < kMinCoordinate || bounds.y() > kMaxCoordinate) {
    *error = "the bounds are outside what X11 takes";
    return false;
  }
  if (native_parent > std::numeric_limits<uint32_t>::max()) {
    *error = "not an X11 window id";
    return false;
  }
  auto* connection = x11::Connection::Get();
  const auto parent = static_cast<x11::Window>(native_parent);
  auto geometry = connection->GetGeometry(parent).Sync();
  if (!geometry) {
    *error = "there is no X11 window " + base::NumberToString(native_parent);
    return false;
  }
  if (geometry->root != connection->default_root()) {
    *error = "the X11 window is on another screen than the engine's";
    return false;
  }

  if (view->offscreen_view_) {
    *error = "an off-screen view has no window to parent; its frames are the "
             "application's to draw";
    return false;
  }
  if (view->window() && view->window()->is_attached_as_inner()) {
    *error = "a frame-embedded view cannot be reparented";
    return false;
  }
  DetachView(view, /*restore=*/false);
  DetachViewNative(view, /*restore=*/false);
  NativeAttached entry;
  entry.view = view->GetWeakPtr();
  entry.window = static_cast<x11::Window>(
      widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget());
  entry.parent = parent;
  entry.bounds = bounds;
  // No window manager is to frame it again, here or after a later unmap.
  extension->SetOverrideRedirect(true);
  // Its own window, or one inside it, cannot be its parent.
  if (Reparent(connection, entry).Sync().error) {
    extension->SetOverrideRedirect(false);
    *error = "X11 refused that window as the parent";
    return false;
  }
  Natives().Add(view, entry);
  Configure(connection, entry);
  if (!widget->IsVisible())
    widget->ShowInactive();
  connection->Flush();
  return true;
}

bool SetAttachedNativeBounds(zebkit_view* view, const gfx::Rect& bounds) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  constexpr int kMaxCoordinate = std::numeric_limits<int16_t>::max();
  constexpr int kMinCoordinate = std::numeric_limits<int16_t>::min();
  entry->bounds = gfx::Rect(
      std::clamp(bounds.x(), kMinCoordinate, kMaxCoordinate),
      std::clamp(bounds.y(), kMinCoordinate, kMaxCoordinate),
      std::clamp(bounds.width(), 1, kMaxCoordinate),
      std::clamp(bounds.height(), 1, kMaxCoordinate));
  Configure(x11::Connection::Get(), *entry);
  x11::Connection::Get()->Flush();
  return true;
}

bool SetAttachedNativeSize(zebkit_view* view, const gfx::Size& size) {
  NativeAttached* entry = NativeOf(view);
  return entry && SetAttachedNativeBounds(
                      view, gfx::Rect(entry->bounds.origin(), size));
}

bool SetAttachedNativeVisible(zebkit_view* view, bool visible) {
  views::Widget* widget = NativeOf(view) ? WidgetOf(view) : nullptr;
  if (!widget)
    return false;
  // Shown without taking the keyboard from the application.
  if (visible)
    widget->ShowInactive();
  else
    widget->Hide();
  return true;
}

bool FocusAttachedNative(zebkit_view* view) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  x11::Connection::Get()
      ->SetInputFocus({x11::InputFocus::Parent, entry->window,
                       x11::Time::CurrentTime})
      .IgnoreError();
  x11::Connection::Get()->Flush();
  return true;
}

bool DetachViewNative(zebkit_view* view, bool restore) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  const x11::Window window = entry->window;
  views::Widget* widget = WidgetOf(view);
  // Back in the root where it is on the screen, for the window manager again.
  const gfx::Rect screen =
      widget ? widget->GetWindowBoundsInScreen() : gfx::Rect();
  Natives().Remove(view);
  auto* connection = x11::Connection::Get();
  connection->ReparentWindow({window, connection->default_root(),
                              static_cast<int16_t>(screen.x()),
                              static_cast<int16_t>(screen.y())});
  if (widget) {
    if (ui::X11Extension* extension = X11ExtensionOf(widget))
      extension->SetOverrideRedirect(false);
    if (restore)
      widget->Show();
    else
      widget->Hide();
  }
  connection->Flush();
  return true;
}

void ForgetAttachedNative(zebkit_view* view) {
  Natives().Remove(view);
}

#elif BUILDFLAG(IS_WIN)

namespace {

// A click takes the keyboard, as a click in a toolkit's own child window does:
// Windows activates only the top-level window, which has the application's focus.
class ClickTakesKeyboard : public ui::HWNDMessageFilter {
 public:
  bool FilterMessage(HWND hwnd,
                     UINT message,
                     WPARAM w_param,
                     LPARAM l_param,
                     LRESULT* result) override {
    // The press itself, or through the page's own child window, which keeps its
    // WM_MOUSEACTIVATE to itself but tells its parent of a press.
    const UINT child_event = LOWORD(w_param);
    const bool press =
        message == WM_MOUSEACTIVATE ||
        (message == WM_PARENTNOTIFY &&
         (child_event == WM_LBUTTONDOWN || child_event == WM_RBUTTONDOWN ||
          child_event == WM_MBUTTONDOWN));
    if (press && ::GetFocus() != hwnd && !::IsChild(hwnd, ::GetFocus()))
      ::SetFocus(hwnd);
    return false;
  }
};

ClickTakesKeyboard* Keyboard() {
  static base::NoDestructor<ClickTakesKeyboard> filter;
  return filter.get();
}

struct NativeAttached {
  HWND window = nullptr;
  HWND parent = nullptr;
  LONG_PTR style = 0;
  LONG_PTR ex_style = 0;
  gfx::Rect bounds;
};

std::map<const zebkit_view*, NativeAttached>& Natives() {
  static base::NoDestructor<std::map<const zebkit_view*, NativeAttached>> attached;
  return *attached;
}

NativeAttached* NativeOf(const zebkit_view* view) {
  auto it = Natives().find(view);
  return it == Natives().end() ? nullptr : &it->second;
}

void Place(const NativeAttached& entry) {
  ::SetWindowPos(entry.window, nullptr, entry.bounds.x(), entry.bounds.y(),
                 entry.bounds.width(), entry.bounds.height(),
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

}  // namespace

bool AttachViewNative(zebkit_view* view,
                      uintptr_t native_parent,
                      const gfx::Rect& bounds,
                      std::string* error) {
  views::Widget* widget = WidgetOf(view);
  if (!widget || zebkit_is_headless()) {
    *error = "the engine runs headless and the view has no window to parent; "
             "draw the page in your window with off-screen views "
             "(<zebkit/offscreen.h>)";
    return false;
  }
  if (view->offscreen_view_) {
    *error = "an off-screen view has no window to parent; its frames are the "
             "application's to draw";
    return false;
  }
  if (view->window() && view->window()->is_attached_as_inner()) {
    *error = "a frame-embedded view cannot be reparented";
    return false;
  }
  if (bounds.width() <= 0 || bounds.height() <= 0) {
    *error = "the bounds are empty";
    return false;
  }
  const HWND parent = reinterpret_cast<HWND>(native_parent);
  if (!::IsWindow(parent)) {
    *error = "there is no window " + base::NumberToString(native_parent);
    return false;
  }
  const HWND window = widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget();
  // Its own window, or one inside it, cannot be its parent.
  if (window == parent || ::IsChild(window, parent)) {
    *error = "that window cannot be the parent";
    return false;
  }
  DetachView(view, /*restore=*/false);
  DetachViewNative(view, /*restore=*/false);
  NativeAttached entry;
  entry.window = window;
  entry.parent = parent;
  entry.bounds = bounds;
  entry.style = ::GetWindowLongPtrW(window, GWL_STYLE);
  entry.ex_style = ::GetWindowLongPtrW(window, GWL_EXSTYLE);
  ::SetWindowLongPtrW(
      window, GWL_STYLE,
      (entry.style & ~(WS_POPUP | WS_OVERLAPPEDWINDOW)) | WS_CHILD | WS_CLIPSIBLINGS);
  ::SetWindowLongPtrW(window, GWL_EXSTYLE,
                      entry.ex_style & ~(WS_EX_APPWINDOW | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME));
  if (!::SetParent(window, parent)) {
    ::SetWindowLongPtrW(window, GWL_STYLE, entry.style);
    ::SetWindowLongPtrW(window, GWL_EXSTYLE, entry.ex_style);
    *error = "Windows refused that window as the parent: error " +
             base::NumberToString(::GetLastError());
    return false;
  }
  Natives()[view] = entry;
  if (aura::Window* native = widget->GetNativeWindow()) {
    if (aura::WindowTreeHost* host = native->GetHost())
      host->Show();
    native->Show();
  }
  ::ShowWindow(window, SW_SHOWNOACTIVATE);
  Place(entry);
  if (view->web_contents())
    view->web_contents()->UpdateWebContentsVisibility(content::Visibility::VISIBLE);
  ui::HWNDSubclass::AddFilterToTarget(window, Keyboard());
  return true;
}

bool SetAttachedNativeBounds(zebkit_view* view, const gfx::Rect& bounds) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  entry->bounds = gfx::Rect(bounds.origin(), gfx::Size(std::max(bounds.width(), 1),
                                                       std::max(bounds.height(), 1)));
  Place(*entry);
  return true;
}

bool SetAttachedNativeSize(zebkit_view* view, const gfx::Size& size) {
  NativeAttached* entry = NativeOf(view);
  return entry && SetAttachedNativeBounds(
                      view, gfx::Rect(entry->bounds.origin(), size));
}

bool SetAttachedNativeVisible(zebkit_view* view, bool visible) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  if (views::Widget* widget = WidgetOf(view)) {
    if (aura::Window* native = widget->GetNativeWindow()) {
      if (visible) {
        if (aura::WindowTreeHost* host = native->GetHost())
          host->Show();
        native->Show();
      } else {
        native->Hide();
      }
    }
  }
  // Shown without taking the keyboard from the application.
  ::ShowWindow(entry->window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
  if (visible)
    Place(*entry);
  if (view->web_contents()) {
    view->web_contents()->UpdateWebContentsVisibility(
        visible ? content::Visibility::VISIBLE : content::Visibility::HIDDEN);
  }
  return true;
}

bool FocusAttachedNative(zebkit_view* view) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  ::SetFocus(entry->window);
  return true;
}

bool DetachViewNative(zebkit_view* view, bool restore) {
  NativeAttached* entry = NativeOf(view);
  if (!entry)
    return false;
  const NativeAttached copy = *entry;
  Natives().erase(view);
  ui::HWNDSubclass::RemoveFilterFromAllTargets(Keyboard());
  for (const auto& [other, attached] : Natives())
    ui::HWNDSubclass::AddFilterToTarget(attached.window, Keyboard());
  // Back on the desktop where it is on the screen.
  RECT screen = {};
  ::GetWindowRect(copy.window, &screen);
  ::SetParent(copy.window, nullptr);
  ::SetWindowLongPtrW(copy.window, GWL_STYLE, copy.style);
  ::SetWindowLongPtrW(copy.window, GWL_EXSTYLE, copy.ex_style);
  ::SetWindowPos(copy.window, nullptr, screen.left, screen.top,
                 screen.right - screen.left, screen.bottom - screen.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  if (views::Widget* widget = WidgetOf(view)) {
    if (restore)
      widget->Show();
    else
      widget->Hide();
  }
  return true;
}

void ForgetAttachedNative(zebkit_view* view) {
  if (Natives().erase(view)) {
    ui::HWNDSubclass::RemoveFilterFromAllTargets(Keyboard());
    for (const auto& [other, attached] : Natives())
      ui::HWNDSubclass::AddFilterToTarget(attached.window, Keyboard());
  }
}

#else  // !defined(ZEBKIT_X11)

bool AttachViewNative(zebkit_view* view,
                      uintptr_t native_parent,
                      const gfx::Rect& bounds,
                      std::string* error) {
  *error = "windows of the application's are not built for this system";
  return false;
}
bool SetAttachedNativeBounds(zebkit_view* view, const gfx::Rect& bounds) {
  return false;
}
bool SetAttachedNativeSize(zebkit_view* view, const gfx::Size& size) {
  return false;
}
bool SetAttachedNativeVisible(zebkit_view* view, bool visible) {
  return false;
}
bool FocusAttachedNative(zebkit_view* view) {
  return false;
}
bool DetachViewNative(zebkit_view* view, bool restore) {
  return false;
}
void ForgetAttachedNative(zebkit_view* view) {}

#endif  // defined(ZEBKIT_X11), BUILDFLAG(IS_WIN)

WindowOwner ViewWindowOwner(const zebkit_view* view) {
  if (view) {
    if (const Window* win = const_cast<zebkit_view*>(view)->window();
        win && win->is_attached_as_inner()) {
      return WindowOwner::kView;
    }
  }
  if (AttachedViews().contains(view))
    return WindowOwner::kView;
#if defined(ZEBKIT_X11) || BUILDFLAG(IS_WIN)
  if (NativeOf(view))
    return WindowOwner::kApplication;
#endif
  return WindowOwner::kEngine;
}

zebkit_native_window NativeWindowForView(zebkit_view* view) {
  // Follow the page's actual native view: its original Widget can be hidden
  // after AttachView has moved the contents into another zebkit window.
  auto* widget = views::Widget::GetTopLevelWidgetForNativeView(
      view->web_contents()->GetNativeView());
  if (!widget)
    return {};
#if defined(ZEBKIT_X11)
  if (!X11ExtensionOf(widget))
    return {};
  auto window = static_cast<x11::Window>(
      widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget());
  bool own = true;
  for (const auto& [owner, attached] : Natives().attached) {
    if (attached.window == window) {
      window = attached.parent;
      own = false;
      break;
    }
  }
  // The top-level window, as GA_ROOT on Windows and the NSWindow on macOS: a
  // dialog is transient for that, not for the child an application attached
  // the page to (TopLevels; kept for the engine's own windows only).
  window = TopLevelWindows().Find(window, own);
  return {ZEBKIT_NATIVE_WINDOW_X11, static_cast<uintptr_t>(window)};
#elif BUILDFLAG(IS_WIN)
  HWND window = widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget();
  HWND root = ::GetAncestor(window, GA_ROOT);
  return root ? zebkit_native_window{ZEBKIT_NATIVE_WINDOW_WIN32, reinterpret_cast<uintptr_t>(root)}
              : zebkit_native_window{};
#else
  return {};
#endif
}

void ExportNativeWindowForView(zebkit_view* view,
                               base::OnceCallback<void(std::string)> done) {
#if BUILDFLAG(IS_LINUX)
  // An X11 page answers with its top-level window, the attached ones' too;
  // anything else (Wayland) asks the platform, which exports the toplevel
  // through xdg-foreign, as Chrome's portal file dialogs ask it.
  const zebkit_native_window window = NativeWindowForView(view);
  if (window.kind == ZEBKIT_NATIVE_WINDOW_X11) {
    std::move(done).Run(base::StringPrintf(
        "x11:%#x", static_cast<unsigned>(window.handle)));
    return;
  }
  auto* widget = views::Widget::GetTopLevelWidgetForNativeView(
      view->web_contents()->GetNativeView());
  auto* delegate = ui::LinuxUiDelegate::GetInstance();
  if (!widget || !widget->GetNativeWindow() ||
      !widget->GetNativeWindow()->GetHost() || !delegate) {
    std::move(done).Run(std::string());
    return;
  }
  delegate->ExportWindowHandle(
      widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget(),
      std::move(done));
#else
  // Windows has no portals: zebkit_view_get_native_window() is its handle.
  std::move(done).Run(std::string());
#endif
}

void SetNativeEmbeddedDialogOwner(views::Widget* dialog_widget,
                                  content::WebContents* contents) {
  zebkit_view* view = ViewOf(contents);
  if (!view || ViewWindowOwner(view) != WindowOwner::kApplication ||
      !dialog_widget || !dialog_widget->GetNativeWindow() ||
      !dialog_widget->GetNativeWindow()->GetHost()) {
    return;
  }
  const zebkit_native_window host = NativeWindowForView(view);
#if BUILDFLAG(IS_WIN)
  if (host.kind == ZEBKIT_NATIVE_WINDOW_WIN32 && host.handle) {
    HWND dlg_hwnd =
        dialog_widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget();
    ::SetWindowLongPtrW(dlg_hwnd, GWLP_HWNDPARENT,
                        static_cast<LONG_PTR>(host.handle));
  }
#elif defined(ZEBKIT_X11)
  if (host.kind == ZEBKIT_NATIVE_WINDOW_X11 && host.handle) {
    auto dlg_xid = static_cast<x11::Window>(
        dialog_widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget());
    x11::Connection::Get()->SetProperty(
        dlg_xid, x11::Atom::WM_TRANSIENT_FOR, x11::Atom::WINDOW,
        static_cast<x11::Window>(host.handle));
    x11::Connection::Get()->Flush();
  }
#endif
}

views::Widget* CreateDialogWidgetForContents(
    content::WebContents* contents,
    std::unique_ptr<views::DialogDelegate> delegate) {
  gfx::NativeWindow window =
      contents ? contents->GetTopLevelNativeWindow() : gfx::NativeWindow();
  if (!window || !views::Widget::GetWidgetForNativeWindow(window))
    return nullptr;
  zebkit_view* view = ViewOf(contents);
  const bool native_embedded =
      view && ViewWindowOwner(view) == WindowOwner::kApplication;
  if (!native_embedded) {
    views::Widget* widget = views::DialogDelegate::CreateDialogWidget(
        std::move(delegate), gfx::NativeWindow(), window);
    widget->StackAtTop();
    return widget;
  }
  delegate->SetModalType(ui::mojom::ModalType::kNone);
  views::Widget* widget = views::DialogDelegate::CreateDialogWidget(
      std::move(delegate), gfx::NativeWindow(), gfx::NativeView());
  gfx::Size size = widget->GetWindowBoundsInScreen().size();
  if (size.IsEmpty() && widget->GetRootView()) {
    const gfx::Size pref = widget->GetRootView()->GetPreferredSize({});
    size = widget->non_client_view()
               ? widget->non_client_view()
                     ->GetWindowBoundsForClientBounds(gfx::Rect(pref))
                     .size()
               : pref;
  }
  const gfx::Rect anchor = window->GetBoundsInScreen();
  if (!size.IsEmpty() && !anchor.IsEmpty()) {
    widget->SetBounds(gfx::Rect(
        anchor.x() + (anchor.width() - size.width()) / 2,
        anchor.y() + (anchor.height() - size.height()) / 2,
        size.width(), size.height()));
  }
  SetNativeEmbeddedDialogOwner(widget, contents);
  return widget;
}

}  // namespace zebkit
