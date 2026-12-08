// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Windows of the system's as views widgets, on Linux and Windows.

#include <memory>

#include "base/check.h"
#include "base/command_line.h"
#include "base/containers/flat_map.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/ptr_util.h"
#include "base/memory/weak_ptr.h"
#include "base/task/sequenced_task_runner.h"
#include "build/build_config.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "ui/aura/client/window_parenting_client.h"
#include "ui/aura/window.h"
#include "ui/aura/window_observer.h"
#include "ui/aura/window_tree_host.h"
#include "ui/aura/window_tree_host_platform.h"
#include "ui/base/metadata/metadata_header_macros.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/display/screen.h"
#include "ui/platform_window/stub/stub_window.h"
#include "ui/views/background.h"
#include "ui/views/controls/webview/web_contents_set_background_color.h"
#include "ui/views/controls/webview/webview.h"
#include "ui/views/layout/box_layout_view.h"
#include "ui/views/layout/fill_layout.h"
#include "ui/views/layout/layout_provider.h"
#include "ui/views/views_delegate.h"
#include "ui/views/widget/desktop_aura/desktop_native_widget_aura.h"
#include "ui/views/widget/desktop_aura/desktop_screen.h"
#include "ui/views/widget/native_widget_aura.h"
#include "ui/views/widget/widget.h"
#include "ui/views/widget/widget_delegate.h"
#include "ui/wm/core/wm_state.h"
#include "zebkit/engine/dock.h"
#include "ui/base/hit_test.h"
#include "ui/compositor/compositor.h"
#include "ui/gfx/geometry/insets.h"
#include "ui/views/widget/widget_observer.h"
#include "ui/views/window/caption_button_types.h"
#include "ui/views/window/frame_caption_button.h"
#include "ui/views/window/frame_view.h"
#include "ui/views/window/non_client_view.h"
#include "ui/views/window/vector_icons/vector_icons.h"
#if BUILDFLAG(IS_OZONE)
#include "ui/ozone/public/ozone_platform.h"
#include "ui/platform_window/platform_window.h"
#endif
#if defined(ZEBKIT_X11)
#include "ui/gfx/x/atom_cache.h"
#include "ui/gfx/x/connection.h"
#include "ui/platform_window/extensions/x11_extension.h"
#endif
#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include <shobjidl.h>
#include <wrl/client.h>

#include "base/no_destructor.h"
#include "ui/base/win/hwnd_subclass.h"
#endif
#include "zebkit/engine/engine.h"
#include "zebkit/engine/include/zebkit/zebkit.h"
#include "zebkit/engine/view.h"
#include "zebkit/engine/window.h"
#include "zebkit/engine/window_platform.h"

namespace zebkit {

namespace {

// Top-level windows and their menus on the desktop; a widget in another, in it.
class ViewsDelegate : public views::ViewsDelegate {
 public:
#if BUILDFLAG(IS_WIN)
  HICON GetSmallWindowIcon() const override { return nullptr; }
#endif
  void OnBeforeWidgetInit(views::Widget::InitParams* params,
                          views::internal::NativeWidgetDelegate* delegate) override {
    if (params->opacity == views::Widget::InitParams::WindowOpacity::kInferred)
      params->opacity = views::Widget::InitParams::WindowOpacity::kOpaque;
    if (params->native_widget)
      return;
    if (params->parent && params->type != views::Widget::InitParams::TYPE_MENU &&
        params->type != views::Widget::InitParams::TYPE_TOOLTIP) {
      params->native_widget = new views::NativeWidgetAura(delegate);
    } else {
      params->native_widget = new views::DesktopNativeWidgetAura(delegate);
    }
  }

 private:
  views::LayoutProvider layout_provider_;
};

// The contents of a window: the page, and on a window's own window nothing else.
class WindowView : public views::View {
  METADATA_HEADER(WindowView, views::View)

 public:
  explicit WindowView(std::unique_ptr<Window> window)
      : window_(std::move(window)) {
    SetBackground(views::CreateSolidBackground(ui::kColorWindowBackground));
    SetUseDefaultFillLayout(true);
  }

  void set_minimum_size(const gfx::Size& size) { minimum_size_ = size; }
  void set_maximum_size(const gfx::Size& size) { maximum_size_ = size; }

  void SetWebContents(content::WebContents* contents, const gfx::Size& size) {
    auto web_view =
        std::make_unique<views::WebView>(contents->GetBrowserContext());
    web_view->SetWebContents(contents);
    web_view->SetPreferredSize(size);
    views::WebView* added = AddChildView(std::move(web_view));
    contents->Focus();
    added->SizeToPreferredSize();
    // Keeps its origin.
    gfx::Rect bounds = GetWidget()->GetWindowBoundsInScreen();
    bounds.set_size(GetWidget()->GetRootView()->GetPreferredSize({}));
    GetWidget()->SetBounds(bounds);
  }

  // views::View: smaller than its first size, unless the application says;
  // as large as the system lets it be, unless maxWidth and maxHeight say (0
  // in one: no limit in it, as views has it).
  gfx::Size GetMinimumSize() const override { return minimum_size_; }
  gfx::Size GetMaximumSize() const override { return maximum_size_; }

 private:
  // Destroyed with the widget, which closes the window.
  std::unique_ptr<Window> window_;
  gfx::Size minimum_size_;
  gfx::Size maximum_size_;
};

BEGIN_METADATA(WindowView)
END_METADATA

// A window the person may close or not (closable): the close button, the
// window manager's close, Alt+F4 come here; the program's close
// (zebkit_view_close(), Destroy()) does not.
class ZebkitWidgetDelegate : public views::WidgetDelegate {
 public:
  void set_closable(bool closable) { closable_ = closable; }
  bool OnCloseRequested(views::Widget::ClosedReason reason) override { return closable_; }

 private:
  bool closable_ = true;
};

#if defined(ZEBKIT_X11)
// What the window manager offers for the window (_MOTIF_WM_HINTS'
// functions, which GNOME's, KDE's, Xfce's and most others honour): its
// buttons and its menu's items, moving and resizing. The decorations the
// frame set (ui::SetUseOSWindowFrame()) are kept.
void SetMotifFunctions(x11::Window window, const WindowOptions& options) {
  constexpr uint32_t kFunctions = 1u << 0, kDecorations = 1u << 1;
  constexpr uint32_t kResize = 1u << 1, kMove = 1u << 2, kMinimize = 1u << 3, kMaximize = 1u << 4,
                     kClose = 1u << 5;
  x11::Connection* connection = x11::Connection::Get();
  const x11::Atom atom = x11::GetAtom("_MOTIF_WM_HINTS");
  std::vector<uint32_t> hints;
  if (!connection->GetArrayProperty(window, atom, &hints) || hints.size() != 5)
    hints = {kDecorations, 0, 1, 0, 0};
  const bool all = options.resizable && options.movable && options.minimizable && options.maximizable &&
                   options.closable;
  if (all) {
    hints[0] &= ~kFunctions;
    hints[1] = 0;
  } else {
    hints[0] |= kFunctions;
    hints[1] = (options.resizable ? kResize : 0) | (options.movable ? kMove : 0) |
               (options.minimizable ? kMinimize : 0) |
               (options.maximizable && options.resizable ? kMaximize : 0) | (options.closable ? kClose : 0);
  }
  connection->SetArrayProperty(window, atom, atom, hints);
}

// _NET_WM_STATE's @state, asked of the window manager as EWMH says, for a
// mapped window: X11Window keeps what the window manager then sets.
void SetNetWmState(x11::Window window, bool enabled, const char* state) {
  x11::Connection* connection = x11::Connection::Get();
  x11::ClientMessageEvent event{.format = 32, .window = window, .type = x11::GetAtom("_NET_WM_STATE")};
  // _NET_WM_STATE_ADD (1) or _REMOVE (0), the state, none, a normal
  // application as the source.
  event.data.data32 = {enabled ? 1u : 0u, static_cast<uint32_t>(x11::GetAtom(state)), 0, 1, 0};
  // SubstructureNotify | SubstructureRedirect (xproto.h's operator| is
  // global, out of reach from here).
  const auto mask = static_cast<x11::EventMask>(static_cast<uint32_t>(x11::EventMask::SubstructureNotify) |
                                                static_cast<uint32_t>(x11::EventMask::SubstructureRedirect));
  connection->SendEvent(event, connection->default_root(), mask);
}
#endif

#if BUILDFLAG(IS_WIN)
// The taskbar's buttons, which skipTaskbar takes a window's from.
Microsoft::WRL::ComPtr<ITaskbarList> TaskbarList() {
  static base::NoDestructor<Microsoft::WRL::ComPtr<ITaskbarList>> taskbar;
  if (!*taskbar && SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                              IID_PPV_ARGS(&*taskbar))))
    (*taskbar)->HrInit();
  return *taskbar;
}

// A window the person cannot move (movable false), as Electron's: its moves
// held where it is, and the system menu's Move refused.
class MoveFilter : public ui::HWNDMessageFilter {
 public:
  void set_movable(bool movable) { movable_ = movable; }
  bool FilterMessage(HWND hwnd, UINT message, WPARAM w_param, LPARAM l_param, LRESULT* result) override {
    if (movable_)
      return false;
    if (message == WM_MOVING) {
      ::GetWindowRect(hwnd, reinterpret_cast<RECT*>(l_param));
      *result = TRUE;
      return true;
    }
    if (message == WM_SYSCOMMAND && (w_param & 0xfff0) == SC_MOVE) {
      *result = 0;
      return true;
    }
    return false;
  }

 private:
  bool movable_ = true;
};
#endif

// While it lives, the widgets made have no window of the system's: an off-screen
// view's, in a process with a display. What Chromium's headless platform gives
// every window, as a root that viz composites into nothing (patches/1072, 1073) with
// no connection to X11 or Wayland. Aura's way to choose a root's platform window
// has no other caller here, and its name is for that.
class ScopedNoSystemWindow
    : public aura::WindowTreeHostPlatform::PlatformWindowFactoryDelegateForTesting {
 public:
  explicit ScopedNoSystemWindow(const gfx::Rect& bounds) : bounds_(bounds) {
    aura::WindowTreeHostPlatform::SetPlatformWindowFactoryDelegateForTesting(this);
  }
  ~ScopedNoSystemWindow() override {
    aura::WindowTreeHostPlatform::SetPlatformWindowFactoryDelegateForTesting(nullptr);
  }

  std::unique_ptr<ui::PlatformWindow> Create(
      aura::WindowTreeHostPlatform* host) override {
    return std::make_unique<ui::StubWindow>(host, true, bounds_);
  }

 private:
  const gfx::Rect bounds_;
};

// What opens from an off-screen view's root, a <select>'s list in its own root
// as menus have, has no system window either.
class NoSystemWindowParenting : public aura::client::WindowParentingClient,
                                public aura::WindowObserver {
 public:
  explicit NoSystemWindowParenting(aura::Window* root)
      : root_(root), inner_(aura::client::GetWindowParentingClient(root)) {
    aura::client::SetWindowParentingClient(root_, this);
    root_->AddObserver(this);
  }
  ~NoSystemWindowParenting() override {
    if (root_) {
      root_->RemoveObserver(this);
      aura::client::SetWindowParentingClient(root_, inner_);
    }
  }

  // aura::WindowObserver: the root goes with the widget, and the client it had
  // before it.
  void OnWindowDestroying(aura::Window* window) override {
    root_->RemoveObserver(this);
    root_ = nullptr;
    inner_ = nullptr;
  }

  aura::Window* GetDefaultParent(aura::Window* window,
                                 const gfx::Rect& bounds,
                                 int64_t display_id) override {
    ScopedNoSystemWindow no_window(bounds);
    return inner_->GetDefaultParent(window, bounds, display_id);
  }

 private:
  raw_ptr<aura::Window> root_;
  raw_ptr<aura::client::WindowParentingClient> inner_;
};

// The frame of an "overlay" or "none" window (<zebkit/window.h>): the page from
// the window's top, under the window's buttons for an overlay, as Chrome draws
// them for an installed web app's Window Controls Overlay. What the system
// does with a title bar (moving, snapping, the system menu, maximizing on a
// double click) it does here from the hit test: resize edges, the buttons,
// HTCAPTION where the drag regions say, the page elsewhere.
class ZebkitFrameView : public views::FrameView {
  METADATA_HEADER(ZebkitFrameView, views::FrameView)

 public:
  ZebkitFrameView(views::Widget* widget, Window* window) : widget_(widget), window_(window) {
    if (window->options().frame != WindowOptions::Frame::kOverlay)
      return;
    auto add = [&](views::Button::PressedCallback callback, views::CaptionButtonIcon icon, int hit,
                   const gfx::VectorIcon& image) {
      auto* button = AddChildView(std::make_unique<views::FrameCaptionButton>(std::move(callback), icon, hit));
      button->SetImage(icon, views::FrameCaptionButton::Animate::kNo, image);
      return button;
    };
    minimize_ = add(base::BindRepeating(&views::Widget::Minimize, base::Unretained(widget)),
                    views::CAPTION_BUTTON_ICON_MINIMIZE, HTMINBUTTON, views::kWindowControlMinimizeOldIcon);
    maximize_ = add(base::BindRepeating(&views::Widget::Maximize, base::Unretained(widget)),
                    views::CAPTION_BUTTON_ICON_MAXIMIZE_RESTORE, HTMAXBUTTON, views::kWindowControlMaximizeOldIcon);
    restore_ = add(base::BindRepeating(&views::Widget::Restore, base::Unretained(widget)),
                   views::CAPTION_BUTTON_ICON_MAXIMIZE_RESTORE, HTMAXBUTTON, views::kWindowControlRestoreOldIcon);
    close_ = add(base::BindRepeating(&views::Widget::CloseWithReason, base::Unretained(widget),
                                     views::Widget::ClosedReason::kCloseButtonClicked),
                 views::CAPTION_BUTTON_ICON_CLOSE, HTCLOSE, views::kWindowControlCloseOldIcon);
    UpdateColors();
  }

  // The title bar area and its buttons, in the content area's DIPs.
  int TitlebarHeight() const {
    return std::max(window_->options().controls_height, kButtonHeight);
  }
  gfx::Rect ButtonsBounds() const {
    if (!close_)
      return gfx::Rect();
    int count = 0;
    for (views::FrameCaptionButton* button : {minimize_.get(), maximize_.get(), restore_.get(), close_.get()})
      if (button && button->GetVisible())
        ++count;
    const int width = kButtonWidth * count;
    return gfx::Rect(std::max(0, this->width() - width), 0, std::min(width, this->width()), TitlebarHeight());
  }
  gfx::Rect Titlebar() const {
    if (!close_)
      return gfx::Rect();
    return gfx::Rect(0, 0, std::max(0, width() - ButtonsBounds().width()), TitlebarHeight());
  }

  void UpdateColors() {
    if (!close_)
      return;
    const WindowOptions& options = window_->options();
    for (views::FrameCaptionButton* button : {minimize_.get(), maximize_.get(), restore_.get(), close_.get()}) {
      if (options.symbol_color)
        button->SetIconColor(*options.symbol_color);
      else if (options.controls_color)
        button->SetBackgroundColor(*options.controls_color);
      button->SetBackground(options.controls_color ? views::CreateSolidBackground(*options.controls_color)
                                                   : nullptr);
    }
    SchedulePaint();
  }

  void UpdateState() {
    if (!close_)
      return;
    const bool maximized = widget_->IsMaximized();
    // In fullscreen the system hides its buttons; so does an overlay.
    const bool shown = !widget_->IsFullscreen();
    maximize_->SetVisible(shown && !maximized && widget_->widget_delegate()->CanMaximize());
    restore_->SetVisible(shown && maximized);
    minimize_->SetVisible(shown && widget_->widget_delegate()->CanMinimize());
    close_->SetVisible(shown && window_->options().closable);
    InvalidateLayout();
    SchedulePaint();
  }

  // views::FrameView:
  gfx::Rect GetBoundsForClientView() const override { return GetLocalBounds(); }
  gfx::Rect GetWindowBoundsForClientBounds(const gfx::Rect& client_bounds) const override {
    return client_bounds;
  }
  int NonClientHitTest(const gfx::Point& point) override {
    if (!bounds().Contains(point))
      return HTNOWHERE;
    const bool resizable = widget_->widget_delegate()->CanResize() && !widget_->IsMaximized() &&
                           !widget_->IsFullscreen();
    const int edge = GetHTComponentForFrame(point, gfx::Insets(kResizeBorder), kResizeCorner, kResizeCorner,
                                            resizable);
    if (edge != HTNOWHERE && edge != HTCAPTION && edge != HTCLIENT)
      return edge;
    for (views::FrameCaptionButton* button : {minimize_.get(), maximize_.get(), restore_.get(), close_.get()}) {
      if (button && button->GetVisible() && button->GetMirroredBounds().Contains(point))
        return button == close_ ? HTCLOSE : button == minimize_ ? HTMINBUTTON : HTMAXBUTTON;
    }
    // Where the page's app-region or the application says: the title bar's,
    // unless the window is not to be moved.
    if (window_->options().movable && window_->InDragRegion(point))
      return HTCAPTION;
    return HTCLIENT;
  }
  void InsertClientView(views::ClientView* client_view) override {
    client_view_ = AddChildViewAt(client_view, 0);
  }
  Views GetChildrenInZOrder() override {
    // The page first, the buttons over it.
    Views ordered;
    if (client_view_)
      ordered.push_back(client_view_.get());
    for (views::View* child : children())
      if (child != client_view_)
        ordered.push_back(child);
    return ordered;
  }
  void Layout(PassKey) override {
    if (client_view_)
      client_view_->SetBoundsRect(GetLocalBounds());
    if (!close_)
      return;
    int x = width();
    for (views::FrameCaptionButton* button : {close_.get(), restore_.get(), maximize_.get(), minimize_.get()}) {
      if (!button->GetVisible())
        continue;
      x -= kButtonWidth;
      button->SetBounds(x, 0, kButtonWidth, TitlebarHeight());
    }
  }

  // The rectangles of the buttons shown, in content DIPs.
  std::vector<gfx::Rect> Controls() const {
    std::vector<gfx::Rect> controls;
    for (views::FrameCaptionButton* button : {minimize_.get(), maximize_.get(), restore_.get(), close_.get()})
      if (button && button->GetVisible())
        controls.push_back(button->bounds());
    return controls;
  }

 private:
  // Windows' own caption buttons are 46 by 32; Linux's desktops near that.
  static constexpr int kButtonWidth = 46;
  static constexpr int kButtonHeight = 32;
  static constexpr int kResizeBorder = 6;
  static constexpr int kResizeCorner = 16;

  raw_ptr<views::Widget> widget_;
  raw_ptr<Window> window_;
  raw_ptr<views::View> client_view_ = nullptr;
  raw_ptr<views::FrameCaptionButton> minimize_ = nullptr, maximize_ = nullptr, restore_ = nullptr,
                                      close_ = nullptr;
};

BEGIN_METADATA(ZebkitFrameView)
END_METADATA

// The state of a window to its Window: the system's changes, whoever made them.
class StateObserver : public views::WidgetObserver {
 public:
  explicit StateObserver(Window* window) : window_(window) {}
  void OnWidgetVisibilityChanged(views::Widget* widget, bool visible) override {
    if (visible) {
      Shown(widget);
      if (on_shown_)
        on_shown_.Run();
    }
    Changed(widget);
  }
  // What a window's system has only of a window shown: its taskbar button,
  // and on X11 the window manager's states.
  void set_on_shown(base::RepeatingClosure on_shown) { on_shown_ = std::move(on_shown); }
  uint64_t BumpFocusGeneration() {
    pending_inner_focus_.reset();
    return ++focus_generation_;
  }
  uint64_t focus_generation() const { return focus_generation_; }
  base::WeakPtr<StateObserver> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }
  void set_pending_inner_focus(base::WeakPtr<content::WebContents> contents) {
    pending_inner_focus_ = std::move(contents);
  }
  void OnWidgetActivationChanged(views::Widget* widget, bool active) override {
    if (active) {
      Shown(widget);
      if (pending_inner_focus_) {
        base::WeakPtr<content::WebContents> inner =
            std::move(pending_inner_focus_);
        const uint64_t gen = focus_generation_;
        base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
            FROM_HERE,
            base::BindOnce(
                [](base::WeakPtr<content::WebContents> target,
                   base::WeakPtr<StateObserver> observer, uint64_t expected) {
                  if (target && (!observer || observer->focus_generation() == expected) &&
                      !target->ContainsOrIsFocusedWebContents()) {
                    target->Focus();
                  }
                },
                std::move(inner), weak_factory_.GetWeakPtr(), gen));
      }
    }
    Changed(widget);
  }
  void OnWidgetBoundsChanged(views::Widget* widget, const gfx::Rect& bounds) override { Changed(widget); }
  void OnWidgetShowStateChanged(views::Widget* widget) override { Changed(widget); }
  void OnWidgetDestroying(views::Widget* widget) override {
#if BUILDFLAG(IS_WIN)
    if (aura::Window* native = widget->GetNativeWindow(); native && native->GetHost())
      ForgetDockWindow(native->GetHost()->GetAcceleratedWidget());
#endif
  }

 private:
  // The taskbar's badge and progress, which a window made after they were set
  // has not had: once its button is there (by its first activation, as
  // Chrome's taskbar decorations).
  void Shown(views::Widget* widget) {
#if BUILDFLAG(IS_WIN)
    if (aura::Window* native = widget->GetNativeWindow(); native && native->GetHost())
      ApplyDockStateToWindow(native->GetHost()->GetAcceleratedWidget());
#endif
  }
  void Changed(views::Widget* widget) {
    if (auto* frame = static_cast<ZebkitFrameView*>(widget->non_client_view()
                                                   ? widget->non_client_view()->frame_view()
                                                   : nullptr);
        frame && window_->options().frame != WindowOptions::Frame::kSystem)
      frame->UpdateState();
    window_->PlatformChanged();
  }
  raw_ptr<Window> window_;
  base::RepeatingClosure on_shown_;
  base::WeakPtr<content::WebContents> pending_inner_focus_;
  uint64_t focus_generation_ = 0;
  base::WeakPtrFactory<StateObserver> weak_factory_{this};
};

class NativePlatform : public WindowPlatform {
 public:
  void Create(Window* window, const gfx::Size& initial_size) override {
    DCHECK(!windows_.contains(window));
    Data& data = windows_[window];
    data.content_size = initial_size;
    // Under --headless the process's platform has no system windows at all.
    const bool no_window =
        window->kind() == Window::Kind::kOffscreen && !zebkit_is_headless();
    data.widget = new views::Widget();
    views::Widget::InitParams params(
        views::Widget::InitParams::NATIVE_WIDGET_OWNS_WIDGET);
    params.bounds = gfx::Rect(initial_size);
    const WindowOptions& options = window->options();
    if (options.position)
      params.bounds.set_origin(*options.position);
    // No system frame: the page from the window's top (FrameView).
    const bool custom = options.frame != WindowOptions::Frame::kSystem && !no_window;
    if (custom)
      params.remove_standard_frame = true;
    // Above other windows from the start: X11's window is mapped with it, as
    // a state set before then is not kept.
    if (options.always_on_top && !no_window)
      params.z_order = OnTopLevelOf(options);
    // The contents own the window; the delegate outlives the widget's use of
    // it as it closes (CleanUp()).
    data.delegate = std::make_unique<ZebkitWidgetDelegate>();
    data.delegate->SetContentsView(
        std::make_unique<WindowView>(base::WrapUnique(window)));
    data.delegate->SetHasWindowSizeControls(true);
    if (custom) {
      data.delegate->SetFrameViewFactory(base::BindRepeating(
          [](Window* window, views::Widget* widget) -> std::unique_ptr<views::FrameView> {
            return std::make_unique<ZebkitFrameView>(widget, window);
          },
          window));
    }
    params.delegate = data.delegate.get();
#if BUILDFLAG(IS_LINUX)
    // The application's own class, which its desktop entry names
    // (StartupWMClass), as Electron's windows have: the program's name.
    params.wm_class_class = base::CommandLine::ForCurrentProcess()
                                ->GetProgram()
                                .BaseName()
                                .AsUTF8Unsafe();
    params.wm_class_name = params.wm_class_class;
#endif
    if (no_window) {
      ScopedNoSystemWindow scoped(params.bounds);
      data.widget->Init(std::move(params));
      data.parenting = std::make_unique<NoSystemWindowParenting>(
          data.widget->GetNativeWindow()->GetRootWindow());
    } else {
      data.widget->Init(std::move(params));
    }
    data.observer = std::make_unique<StateObserver>(window);
    data.widget->AddObserver(data.observer.get());
    if (!no_window && HasSystemWindow(window)) {
      data.observer->set_on_shown(base::BindRepeating(&NativePlatform::ApplyShownOptions,
                                                      base::Unretained(this), window));
#if BUILDFLAG(IS_WIN)
      data.move_filter = std::make_unique<MoveFilter>();
      ui::HWNDSubclass::AddFilterToTarget(HwndOf(data.widget), data.move_filter.get());
#endif
    }
    ApplyWindowOptions(window, data);
    // Shown in SetContents(), so that the platform window need not change its
    // size again for the layout.
  }

  void SetContents(Window* window) override {
    Data& data = windows_[window];
    ViewOf(data.widget)->SetWebContents(window->web_contents(), data.content_size);
    ApplyBackground(window, data);
    // Hidden until the "show" action, when the options say so: not shown, not
    // activated.
    if (window->options().show) {
      data.widget->GetNativeWindow()->GetHost()->Show();
      data.widget->Show();
      if (window->web_contents())
        window->web_contents()->Focus();
    }
    window->PlatformChanged();
  }

  void ResizeContents(Window* window, const gfx::Size& content_size) override {
    Data* data = Find(window);
    views::Widget* widget = data ? data->widget.get() : nullptr;
    // A window of the system's: its content area that size, the frame
    // around it, as macOS's does; without one, the page.
    if (!widget || !HasSystemWindow(window) || !widget->non_client_view()) {
      if (window->web_contents())
        window->web_contents()->Resize(gfx::Rect(content_size));
      return;
    }
    const gfx::Rect client(widget->GetClientAreaBoundsInScreen().origin(), content_size);
    widget->SetBounds(widget->non_client_view()->GetWindowBoundsForClientBounds(client));
  }

  void SetTitle(Window* window, const std::u16string& title) override {
    if (Data* data = Find(window))
      data->widget->widget_delegate()->SetTitle(title);
  }

  gfx::NativeWindow GetNativeWindow(Window* window) override {
    Data* data = Find(window);
    return data ? data->widget->GetNativeWindow() : gfx::NativeWindow();
  }

  void CleanUp(Window* window) override {
    auto found = windows_.find(window);
    if (found->second.widget && found->second.observer)
      found->second.widget->RemoveObserver(found->second.observer.get());
#if BUILDFLAG(IS_WIN)
    if (found->second.move_filter)
      ui::HWNDSubclass::RemoveFilterFromAllTargets(found->second.move_filter.get());
#endif
    base::SequencedTaskRunner::GetCurrentDefault()->DeleteSoon(
        FROM_HERE, std::move(found->second.delegate));
    windows_.erase(found);
  }

  bool Destroy(Window* window) override {
    Data* data = Find(window);
    if (!data)
      return false;
    // Before the widget frees the root, and the client under this one.
    data->parenting.reset();
    data->widget->CloseNow();
    return true;
  }

  void BringToFront(Window* window) override {
    auto observer_for = [&](views::Widget* target) -> StateObserver* {
      if (!target)
        return nullptr;
      for (auto& [w, d] : windows_) {
        if (d.widget.get() == target && d.observer)
          return d.observer.get();
      }
      return nullptr;
    };
    if (window->is_attached_as_inner()) {
      content::WebContents* inner = window->web_contents();
      content::WebContents* outer =
          inner ? inner->GetOutermostWebContents() : nullptr;
      views::Widget* host =
          outer ? views::Widget::GetWidgetForNativeWindow(
                      outer->GetTopLevelNativeWindow())
                : nullptr;
      StateObserver* host_observer = observer_for(host);
      const uint64_t gen =
          host_observer ? host_observer->BumpFocusGeneration() : 0;
      const bool outer_was_focused =
          outer && outer->GetRenderWidgetHostView() &&
          outer->GetRenderWidgetHostView()->HasFocus();
      if (host && !host->IsActive()) {
        if (host_observer && inner)
          host_observer->set_pending_inner_focus(inner->GetWeakPtr());
        host->Activate();
      }
      if (inner)
        inner->Focus();
      if (!outer_was_focused && outer && inner && outer->GetPrimaryMainFrame()) {
        outer->GetPrimaryMainFrame()->InsertVisualStateCallback(base::BindOnce(
            [](base::WeakPtr<content::WebContents> target,
               base::WeakPtr<StateObserver> observer, uint64_t expected,
               bool /*success*/) {
              if (target &&
                  (!observer || observer->focus_generation() == expected) &&
                  !target->ContainsOrIsFocusedWebContents()) {
                target->Focus();
              }
            },
            inner->GetWeakPtr(),
            host_observer ? host_observer->GetWeakPtr() : nullptr, gen));
      }
      return;
    }
    if (zebkit_view* view = zebkit::ViewOf(window->web_contents());
        view && ViewWindowOwner(view) == WindowOwner::kApplication) {
      FocusAttachedNative(view);
      if (window->web_contents())
        window->web_contents()->Focus();
      return;
    }
    views::Widget* host_widget =
        window->web_contents()
            ? views::Widget::GetTopLevelWidgetForNativeView(
                  window->web_contents()->GetNativeView())
            : nullptr;
    if (host_widget) {
      if (StateObserver* obs = observer_for(host_widget))
        obs->BumpFocusGeneration();
      host_widget->Activate();
    } else if (Data* data = Find(window)) {
      if (data->observer)
        data->observer->BumpFocusGeneration();
      data->widget->Activate();
    }
    if (window->web_contents())
      window->web_contents()->Focus();
  }

  void DetachContentsForInnerAttach(Window* window) override {
    Data* data = Find(window);
    if (!data || !data->widget)
      return;
    if (views::View* root = data->widget->GetRootView()) {
      auto detach_in = [&](auto& self, views::View* v) -> void {
        if (auto* wv = views::AsViewClass<views::WebView>(v)) {
          if (wv->web_contents() == window->web_contents())
            wv->SetWebContents(nullptr);
        }
        for (views::View* child : v->children())
          self(self, child);
      };
      detach_in(detach_in, root);
    }
    data->widget->Hide();
  }

  void SetSizeLimits(Window* window,
                     const gfx::Size& minimum,
                     bool resizable) override {
    Data* data = Find(window);
    views::Widget* widget = data ? data->widget.get() : nullptr;
    if (!widget)
      return;
    ViewOf(widget)->set_minimum_size(minimum);
    widget->widget_delegate()->SetCanResize(resizable);
    widget->widget_delegate()->SetCanMaximize(resizable && window->options().maximizable);
    widget->OnSizeConstraintsChanged();
    if (auto* frame = FrameOf(window)) {
      frame->UpdateState();
      widget->LayoutRootViewIfNecessary();
    }
#if defined(ZEBKIT_X11)
    if (OnX11() && HasSystemWindow(window)) {
      WindowOptions options = window->options();
      options.resizable = resizable;
      SetMotifFunctions(static_cast<x11::Window>(widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget()),
                        options);
    }
#endif
  }

  WindowCapabilities Capabilities(Window* window) override {
    WindowCapabilities capabilities;
    if (zebkit_is_headless() || (window && !HasSystemWindow(window)))
      return capabilities;
    capabilities.overlay = true;
    capabilities.none = true;
    capabilities.actions = true;
    capabilities.controls_drawn_by_engine = true;
    capabilities.controls_height = true;
#if BUILDFLAG(IS_OZONE)
    // Wayland's compositor places windows; X11's window manager takes a place.
    capabilities.position =
        ui::OzonePlatform::GetInstance()->GetPlatformProperties().supports_global_screen_coordinates;
    // X11's window manager is asked through EWMH and Motif's hints; Wayland's
    // xdg-shell has no stacking, opacity, workspaces, taskbar or moves of the
    // client's (crbug.com/374244479). The buttons there are the engine's or
    // views': hidden as the options say.
    const bool x11 = OnX11();
    capabilities.always_on_top = x11;
    capabilities.opacity = x11;
    capabilities.buttons = true;
    capabilities.movable = x11;
    capabilities.skip_taskbar = x11;
    capabilities.visible_on_all_workspaces = x11;
    capabilities.aspect_ratio = x11;
#else
    capabilities.aspect_ratio = true;
    capabilities.content_protection = true;
    capabilities.position = true;
    capabilities.always_on_top = true;
    capabilities.opacity = true;
    capabilities.buttons = true;
    capabilities.movable = true;
    capabilities.skip_taskbar = true;
    // Windows' virtual desktops have no API to show a window on all of them.
    capabilities.visible_on_all_workspaces = false;
#endif
    // The system's (DWM's) or the compositor's shadow.
    capabilities.shadow = false;
    return capabilities;
  }

  WindowGeometry Geometry(Window* window) override {
    WindowGeometry geometry = WindowPlatform::Geometry(window);
    Data* data = Find(window);
    if (!data)
      return geometry;
    views::Widget* widget = data->widget;
    geometry.state = widget->IsFullscreen()  ? WindowGeometry::State::kFullscreen
                     : widget->IsMinimized() ? WindowGeometry::State::kMinimized
                     : widget->IsMaximized() ? WindowGeometry::State::kMaximized
                                             : WindowGeometry::State::kNormal;
    geometry.visible = widget->IsVisible();
    geometry.focused = widget->IsActive();
    geometry.always_on_top = HasSystemWindow(window) && widget->GetZOrderLevel() != ui::ZOrderLevel::kNormal;
    geometry.bounds = widget->GetWindowBoundsInScreen();
    geometry.content = widget->GetClientAreaBoundsInScreen().size();
    if (auto* compositor = widget->GetCompositor())
      geometry.scale = compositor->device_scale_factor();
    if (auto* frame = FrameOf(window); frame && window->options().frame == WindowOptions::Frame::kOverlay &&
                                       geometry.state != WindowGeometry::State::kFullscreen) {
      geometry.titlebar = frame->Titlebar();
      geometry.controls = frame->Controls();
    }
    return geometry;
  }

  bool PerformAction(Window* window, WindowAction action, std::string* error) override {
    Data* data = Find(window);
    if (!data || !HasSystemWindow(window))
      return WindowPlatform::PerformAction(window, action, error);
    views::Widget* widget = data->widget;
    switch (action) {
      case WindowAction::kShow:
        widget->GetNativeWindow()->GetHost()->Show();
        widget->Show();
        break;
      case WindowAction::kHide: widget->Hide(); break;
      case WindowAction::kMinimize: widget->Minimize(); break;
      case WindowAction::kMaximize:
        if (!widget->widget_delegate()->CanMaximize()) {
          *error = "unsupported: the window is not resizable";
          return false;
        }
        widget->Maximize();
        break;
      case WindowAction::kRestore: widget->Restore(); break;
      case WindowAction::kFullscreen: widget->SetFullscreen(true); break;
      case WindowAction::kExitFullscreen: widget->SetFullscreen(false); break;
      case WindowAction::kClose: break;  // zebkit_view_request_close(), in window_api.cc.
      case WindowAction::kCenter: widget->CenterWindow(widget->GetWindowBoundsInScreen().size()); break;
      case WindowAction::kRequestAttention: widget->FlashFrame(true); break;
      case WindowAction::kCancelAttention: widget->FlashFrame(false); break;
    }
    return true;
  }

  void OptionsChanged(Window* window) override {
    Data* data = Find(window);
    if (!data)
      return;
    views::Widget* widget = data->widget;
    const WindowOptions& options = window->options();
    if (options.position && options.position_specified &&
        widget->GetWindowBoundsInScreen().origin() != *options.position) {
      gfx::Rect bounds = widget->GetWindowBoundsInScreen();
      bounds.set_origin(*options.position);
      widget->SetBounds(bounds);
    }
    ApplyBackground(window, *data);
    ApplyWindowOptions(window, *data);
    if (auto* frame = FrameOf(window)) {
      frame->UpdateColors();
      frame->UpdateState();
      widget->LayoutRootViewIfNecessary();
    }
  }

  void SetFullscreen(Window* window, bool fullscreen) override {
    if (Data* data = Find(window); data && HasSystemWindow(window))
      data->widget->SetFullscreen(fullscreen);
  }

 private:
  struct Data {
    gfx::Size content_size;
    std::unique_ptr<StateObserver> observer;
    // Destroys itself, through CloseNow().
    raw_ptr<views::Widget> widget = nullptr;
    std::unique_ptr<views::WidgetDelegate> delegate;
    std::unique_ptr<NoSystemWindowParenting> parenting;
#if BUILDFLAG(IS_WIN)
    std::unique_ptr<MoveFilter> move_filter;
    bool layered = false;
    bool taskbar_removed = false;
#endif
  };

  // The window's, while it has a widget; never inserts one.
  Data* Find(Window* window) {
    auto found = windows_.find(window);
    return found != windows_.end() && found->second.widget ? &found->second : nullptr;
  }

  // A window the system shows: not headless and not off-screen.
  static bool HasSystemWindow(Window* window) {
    return !zebkit_is_headless() && window->kind() != Window::Kind::kOffscreen;
  }

#if BUILDFLAG(IS_OZONE)
  static bool OnX11() {
    return ui::OzonePlatform::GetPlatformNameForTest() == "x11";
  }
#endif
#if BUILDFLAG(IS_WIN)
  static HWND HwndOf(views::Widget* widget) {
    return widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget();
  }
#endif

  // The options a views widget has a setting for, and those of the system's
  // window under it; again for those a system keeps only of a shown window
  // (ApplyShownOptions()).
  void ApplyWindowOptions(Window* window, Data& data) {
    views::Widget* widget = data.widget;
    const WindowOptions& options = window->options();
    auto* delegate = static_cast<ZebkitWidgetDelegate*>(data.delegate.get());
    ViewOf(widget)->set_maximum_size(options.maximum);
    delegate->SetCanMinimize(options.minimizable);
    delegate->SetCanMaximize(delegate->CanResize() && options.maximizable);
    delegate->SetCanFullscreen(options.fullscreenable);
    delegate->set_closable(options.closable);
    delegate->SetShowCloseButton(options.closable);
    widget->OnSizeConstraintsChanged();
    if (auto* frame = FrameOf(window)) {
      frame->UpdateState();
      widget->LayoutRootViewIfNecessary();
    }
    if (!HasSystemWindow(window))
      return;
    const ui::ZOrderLevel level = OnTopLevelOf(options);
    if (widget->GetZOrderLevel() != level)
      widget->SetZOrderLevel(level);
    // The content area's proportions while resizing (views keeps them).
    if (options.aspect_ratio > 0)
      widget->SetAspectRatio(gfx::SizeF(options.aspect_ratio, 1));
    else
      widget->SetAspectRatio(gfx::SizeF());
#if BUILDFLAG(IS_WIN)
    // Out of screenshots and capture (SetWindowDisplayAffinity).
    if (widget->AreScreenshotsAllowed() == options.content_protection)
      widget->SetAllowScreenshots(!options.content_protection);
#endif
#if BUILDFLAG(IS_OZONE)
    if (OnX11()) {
      // The window manager's opacity (_NET_WM_WINDOW_OPACITY, a compositing
      // one's), not the layer's, which would darken the page over black.
      auto* host = aura::WindowTreeHostPlatform::GetHostForWindow(widget->GetNativeWindow());
      if (host && host->platform_window())
        host->platform_window()->SetOpacity(options.opacity);
      if (widget->IsVisibleOnAllWorkspaces() != options.visible_on_all_workspaces)
        widget->SetVisibleOnAllWorkspaces(options.visible_on_all_workspaces);
#if defined(ZEBKIT_X11)
      if (host)
        SetMotifFunctions(static_cast<x11::Window>(host->GetAcceleratedWidget()), options);
#endif
    }
#endif
#if BUILDFLAG(IS_WIN)
    const HWND hwnd = HwndOf(widget);
    data.move_filter->set_movable(options.movable);
    // The title bar's close button and the system menu's Close, greyed.
    if (HMENU menu = ::GetSystemMenu(hwnd, FALSE))
      ::EnableMenuItem(menu, SC_CLOSE, MF_BYCOMMAND | (options.closable ? MF_ENABLED : MF_GRAYED));
    // A layered window's alpha, as Electron's: DWM composites it.
    const bool layered = options.opacity < 1;
    if (layered != data.layered) {
      const LONG style = ::GetWindowLong(hwnd, GWL_EXSTYLE);
      ::SetWindowLong(hwnd, GWL_EXSTYLE, layered ? style | WS_EX_LAYERED : style & ~WS_EX_LAYERED);
      data.layered = layered;
      if (!layered) {
        ::RedrawWindow(hwnd, nullptr, nullptr,
                       RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
      }
    }
    if (layered)
      ::SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(options.opacity * 255 + 0.5f), LWA_ALPHA);
#endif
    if (widget->IsVisible())
      ApplyShownOptions(window);
  }

  // What the system has only of a shown window: Windows' taskbar button, the
  // window manager's states on X11 (a state asked before the window is mapped
  // is lost there).
  void ApplyShownOptions(Window* window) {
    Data* data = Find(window);
    if (!data || !HasSystemWindow(window))
      return;
    const WindowOptions& options = window->options();
#if defined(ZEBKIT_X11)
    if (OnX11()) {
      const auto xwindow =
          static_cast<x11::Window>(data->widget->GetNativeWindow()->GetHost()->GetAcceleratedWidget());
      SetNetWmState(xwindow, options.skip_taskbar, "_NET_WM_STATE_SKIP_TASKBAR");
      if (options.always_on_top)
        data->widget->SetZOrderLevel(OnTopLevelOf(options));
    }
#endif
#if BUILDFLAG(IS_WIN)
    if (options.skip_taskbar != data->taskbar_removed) {
      if (auto taskbar = TaskbarList()) {
        const HWND hwnd = HwndOf(data->widget);
        if (SUCCEEDED(options.skip_taskbar ? taskbar->DeleteTab(hwnd) : taskbar->AddTab(hwnd)))
          data->taskbar_removed = options.skip_taskbar;
      }
    } else if (options.skip_taskbar) {
      // A shown window gets its button again: taken each time.
      if (auto taskbar = TaskbarList())
        taskbar->DeleteTab(HwndOf(data->widget));
    }
#endif
  }

  // alwaysOnTop's level: views has the floating one and, above it, the UI
  // elements' and the security surfaces' (topmost all three on Windows; the
  // window manager's "above" on X11).
  static ui::ZOrderLevel OnTopLevelOf(const WindowOptions& options) {
    if (!options.always_on_top)
      return ui::ZOrderLevel::kNormal;
    switch (options.on_top_level) {
      case WindowOptions::OnTopLevel::kFloating: return ui::ZOrderLevel::kFloatingWindow;
      case WindowOptions::OnTopLevel::kStatus: return ui::ZOrderLevel::kFloatingUIElement;
      case WindowOptions::OnTopLevel::kScreenSaver: return ui::ZOrderLevel::kSecuritySurface;
    }
    return ui::ZOrderLevel::kFloatingWindow;
  }

  static WindowView* ViewOf(views::Widget* widget) {
    return static_cast<WindowView*>(widget->widget_delegate()->GetContentsView());
  }

  ZebkitFrameView* FrameOf(Window* window) {
    Data* data = Find(window);
    if (!data || window->options().frame == WindowOptions::Frame::kSystem || !data->widget->non_client_view())
      return nullptr;
    return static_cast<ZebkitFrameView*>(data->widget->non_client_view()->frame_view());
  }

  // The window's colour before the page's first frame and under a transparent
  // page: the options', or the toolkit's. Keep the parent WebContents layer
  // transparent when attached-below guest views sit underneath it.
  static void ApplyBackground(Window* window, Data& data) {
    const SkColor color = window->options().background.value_or(
        data.widget->GetColorProvider()->GetColor(ui::kColorWindowBackground));
    ViewOf(data.widget)->SetBackground(views::CreateSolidBackground(color));
    if (!window->web_contents())
      return;
    const bool has_below = HasAttachedBelowWindow(window);
    window->web_contents()->SetPageBaseBackgroundColor(
        has_below ? std::optional<SkColor>(SK_ColorTRANSPARENT)
                  : window->options().background);
    const SkColor rwhv_color =
        has_below ? SK_ColorTRANSPARENT
                  : (SkColorGetA(color) == SK_AlphaOPAQUE ? color : SK_ColorTRANSPARENT);
    // Again for a change: it keeps the colour it was made with otherwise.
    window->web_contents()->RemoveUserData(views::WebContentsSetBackgroundColor::UserDataKey());
    views::WebContentsSetBackgroundColor::CreateForWebContentsWithColor(window->web_contents(), rwhv_color);
    if (content::RenderWidgetHostView* rwhv =
            window->web_contents()->GetRenderWidgetHostView()) {
      rwhv->SetBackgroundColor(rwhv_color);
    }
  }

  base::flat_map<Window*, Data> windows_;
};

NativePlatform* g_native = nullptr;
wm::WMState* g_wm_state = nullptr;
display::Screen* g_screen = nullptr;
ViewsDelegate* g_views_delegate = nullptr;

}  // namespace

void InitializePlatforms() {
  g_wm_state = new wm::WMState();
  if (!display::Screen::HasScreen())
    g_screen = views::CreateDesktopScreen().release();
  g_views_delegate = new ViewsDelegate();
  g_native = new NativePlatform();
}

void ShutdownPlatforms() {
  delete g_native;
  g_native = nullptr;
  delete g_views_delegate;
  g_views_delegate = nullptr;
  delete g_screen;
  g_screen = nullptr;
  delete g_wm_state;
  g_wm_state = nullptr;
}

WindowPlatform* PlatformFor(Window::Kind kind) {
  return g_native;
}

}  // namespace zebkit
