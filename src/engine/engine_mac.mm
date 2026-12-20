// What the engine does on macOS alone: where the framework and its helper
// are, the helper's sandbox, the application's menu, and views that are
// not in a window when there is to be none (--headless).

#include "zebkit/engine/engine.h"
#include "zebkit/engine/page_internal.h"

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/apple/bundle_locations.h"
#include "base/containers/flat_map.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/path_service.h"
#include "base/strings/string_util.h"
#include "base/strings/sys_string_conversions.h"
#include "base/task/current_thread.h"
#include "base/task/single_thread_task_runner.h"
#include "components/input/native_web_keyboard_event.h"
#include "content/public/browser/context_factory.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/content_paths.h"
#include "zebkit/engine/application_mac.h"
#include "zebkit/engine/window.h"
#include "sandbox/mac/seatbelt_exec.h"
#include "services/device/public/cpp/geolocation/geolocation_system_permission_manager.h"
#include "services/device/public/cpp/geolocation/system_geolocation_source_apple.h"
#include "third_party/blink/public/common/input/web_input_event.h"
#include "ui/events/keycodes/keyboard_codes.h"
#include "ui/views/layout/layout_provider.h"
#include "ui/views/views_delegate.h"
#include "zebkit/engine/app.h"
#include "zebkit/engine/dock.h"
#include "zebkit/engine/attached_views.h"
#include "zebkit/engine/view.h"

// Menu items of the application's (zebkit_app_set_menu()).
@interface ZebkitMenuTarget : NSObject
- (void)menuItem:(NSMenuItem*)item;
@end

@implementation ZebkitMenuTarget
- (void)menuItem:(NSMenuItem*)item {
  zebkit::RunMenuItem(base::SysNSStringToUTF8(item.representedObject));
}
// The application's own items as zebkit_app_update_menu_item() left them.
- (BOOL)validateMenuItem:(NSMenuItem*)item {
  return zebkit::MenuItemEnabled(base::SysNSStringToUTF8(item.representedObject));
}
@end

// What the system asks of the application (app.h).
@interface ZebkitAppDelegate : NSObject <NSApplicationDelegate>
@end

// The Dock's menu's items (dock.h).
@interface ZebkitDockMenuTarget : NSObject
- (void)dockItem:(NSMenuItem*)item;
@end

@implementation ZebkitDockMenuTarget
- (void)dockItem:(NSMenuItem*)item {
  zebkit::RunDockMenuItem(base::SysNSStringToUTF8(item.representedObject));
}
@end

static void AddDockItems(NSMenu* menu, const std::vector<zebkit::MenuItem>& items, ZebkitDockMenuTarget* target) {
  for (const zebkit::MenuItem& item : items) {
    if (item.separator) {
      [menu addItem:[NSMenuItem separatorItem]];
      continue;
    }
    NSMenuItem* entry = [[NSMenuItem alloc] initWithTitle:base::SysUTF8ToNSString(item.title)
                                                   action:@selector(dockItem:)
                                            keyEquivalent:@""];
    entry.target = target;
    entry.enabled = item.enabled;
    entry.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
    entry.representedObject = base::SysUTF8ToNSString(item.id);
    if (!item.items.empty()) {
      entry.submenu = [[NSMenu alloc] initWithTitle:entry.title];
      entry.submenu.autoenablesItems = NO;
      AddDockItems(entry.submenu, item.items, target);
    }
    [menu addItem:entry];
  }
}

@implementation ZebkitAppDelegate
- (NSMenu*)applicationDockMenu:(NSApplication*)sender {
  if (zebkit::DockMenu().empty())
    return nil;
  static ZebkitDockMenuTarget* target = [[ZebkitDockMenuTarget alloc] init];
  NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
  menu.autoenablesItems = NO;
  AddDockItems(menu, zebkit::DockMenu(), target);
  return menu;
}
- (void)application:(NSApplication*)application openURLs:(NSArray<NSURL*>*)urls {
  std::vector<std::string> paths;
  for (NSURL* url in urls) {
    if (url.isFileURL)
      paths.push_back(base::SysNSStringToUTF8(url.path));
  }
  if (!paths.empty())
    zebkit::OpenFiles(paths);
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)application
                    hasVisibleWindows:(BOOL)visible {
  if (!visible)
    zebkit::Reopen();
  return YES;
}

// The application quits through zebkit_quit(), which closes its views
// first, or not at all, as the application decides.
- (NSApplicationTerminateReply)applicationShouldTerminate:
    (NSApplication*)application {
  zebkit::QuitRequested();
  return NSTerminateCancel;
}
@end

namespace zebkit {

base::FilePath HelperPath(const base::FilePath& library) {
  return library.Append("Helpers")
      .Append("Zebkit Helper.app")
      .Append("Contents")
      .Append("MacOS")
      .Append("Zebkit Helper");
}

void SetUpBundle(const base::FilePath& library) {
  // Chromium finds its resources, ICU's data, V8's snapshot and ANGLE's
  // libraries in the framework bundle, which is zebkit's and not one
  // inside the application.
  base::apple::SetOverrideFrameworkBundlePath(library);
  base::PathService::OverrideAndCreateIfNeeded(
      content::CHILD_PROCESS_EXE, HelperPath(library), /*is_absolute=*/true,
      /*create=*/false);
}

bool EnterHelperSandbox(int argc, char** argv) {
  // The browser asks for the sandbox on the helper's command line; the
  // helper enters it before anything else runs, as Chrome's helpers do.
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) != 0)
    return false;
  sandbox::SeatbeltExecServer::CreateFromArgumentsResult seatbelt =
      sandbox::SeatbeltExecServer::CreateFromArguments(path.c_str(), argc,
                                                       argv);
  if (!seatbelt.sandbox_required)
    return true;
  return seatbelt.server && seatbelt.server->InitializeSandbox();
}

namespace {

NSMenuItem* NewMenuItem(NSString* title, SEL action, NSString* key) {
  return [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
}

// The system's Services menu, taken out of the item it is in: a menu bar
// set again still has it, and AppKit throws for a menu put in two items.
NSMenu* ServicesMenu() {
  NSMenu* services = NSApp.servicesMenu;
  if (!services) {
    services = [[NSMenu alloc] initWithTitle:@"Services"];
    NSApp.servicesMenu = services;
  }
  if (NSMenu* holder = services.supermenu) {
    NSInteger index = [holder indexOfItemWithSubmenu:services];
    if (index >= 0)
      [holder itemAtIndex:index].submenu = nil;
  }
  return services;
}

NSMenu* Submenu(NSMenu* main, NSString* title) {
  NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title
                                                action:nullptr
                                         keyEquivalent:@""];
  NSMenu* menu = [[NSMenu alloc] initWithTitle:title];
  item.submenu = menu;
  [main addItem:item];
  return menu;
}

// The selector of a standard command (zebkit_app_set_menu()'s roles).
SEL RoleAction(const std::string& role) {
  static const struct {
    const char* role;
    SEL action;
  } kRoles[] = {
      {"undo", @selector(undo:)},
      {"redo", @selector(redo:)},
      {"cut", @selector(cut:)},
      {"copy", @selector(copy:)},
      {"paste", @selector(paste:)},
      {"pasteAndMatchStyle", @selector(pasteAndMatchStyle:)},
      {"selectAll", @selector(selectAll:)},
      {"minimize", @selector(performMiniaturize:)},
      {"zoom", @selector(performZoom:)},
      {"close", @selector(performClose:)},
      {"fullscreen", @selector(toggleFullScreen:)},
      {"front", @selector(arrangeInFront:)},
      {"quit", @selector(terminate:)},
      {"hide", @selector(hide:)},
      {"hideOthers", @selector(hideOtherApplications:)},
      {"showAll", @selector(unhideAllApplications:)},
      {"about", @selector(orderFrontStandardAboutPanel:)},
  };
  for (const auto& entry : kRoles) {
    if (role == entry.role)
      return entry.action;
  }
  return nullptr;
}

// A menu item's key for Cocoa: a character, or a function key's.
NSString* KeyEquivalent(const std::string& key) {
  if (key.size() >= 2 && (key[0] == 'f' || key[0] == 'F')) {
    const int n = atoi(key.c_str() + 1);
    if (n >= 1 && n <= 24) {
      const unichar c = static_cast<unichar>(NSF1FunctionKey + n - 1);
      return [NSString stringWithCharacters:&c length:1];
    }
  }
  return base::SysUTF8ToNSString(base::ToLowerASCII(key));
}

void AddItems(NSMenu* menu, const std::vector<MenuItem>& items) {
  static ZebkitMenuTarget* target = [[ZebkitMenuTarget alloc] init];
  for (const MenuItem& item : items) {
    if (item.separator) {
      [menu addItem:[NSMenuItem separatorItem]];
      continue;
    }
    if (item.role == "services") {
      NSMenuItem* services = NewMenuItem(
          base::SysUTF8ToNSString(item.title.empty() ? "Services" : item.title),
          nullptr, @"");
      services.submenu = ServicesMenu();
      [menu addItem:services];
      continue;
    }
    std::string title = item.title;
    if (title.empty() && !item.role.empty()) {
      title = item.role;
      title[0] = base::ToUpperASCII(title[0]);
    }
    NSMenuItem* entry = NewMenuItem(base::SysUTF8ToNSString(title), nullptr,
                                 KeyEquivalent(item.key));
    if (!item.items.empty()) {
      entry.submenu =
          [[NSMenu alloc] initWithTitle:base::SysUTF8ToNSString(title)];
      AddItems(entry.submenu, item.items);
    } else if (!item.role.empty()) {
      entry.action = RoleAction(item.role);
    } else {
      entry.target = target;
      entry.action = @selector(menuItem:);
      entry.representedObject = base::SysUTF8ToNSString(item.id);
    }
    entry.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
    if (!item.key.empty()) {
      NSEventModifierFlags mask = NSEventModifierFlagCommand;
      if (item.modifiers & kMenuShift)
        mask |= NSEventModifierFlagShift;
      if (item.modifiers & kMenuAlt)
        mask |= NSEventModifierFlagOption;
      if (item.modifiers & kMenuCtrl)
        mask |= NSEventModifierFlagControl;
      entry.keyEquivalentModifierMask = mask;
    }
    [menu addItem:entry];
  }
}

// The views delegate, which on macOS nothing else makes: zebkit.ui's
// windows are views widgets, which draw with content's compositor.
class ViewsDelegate : public views::ViewsDelegate {
 public:
  ui::ContextFactory* GetContextFactory() override {
    return content::GetContextFactory();
  }
};

}  // namespace

void SetUpApplication(bool headless) {
  NSApplication* app = NSApplication.sharedApplication;
  // A program that is not in an application bundle may not come to the
  // front unless it says it is a regular application. Without windows it
  // has no Dock icon and no menu bar, whatever its bundle says, as Chromium's
  // headless shell does (headless_content_main_delegate_mac.mm).
  [app setActivationPolicy:headless ? NSApplicationActivationPolicyAccessory
                                    : NSApplicationActivationPolicyRegular];
  // Files from the Finder, the Dock's reopen and quit (app.h). Content
  // sets no delegate of its own.
  static ZebkitAppDelegate* delegate = [[ZebkitAppDelegate alloc] init];
  app.delegate = delegate;
  SetUpMenuBar();
  // Location permission is the system's, as in Chrome (patches/0014).
  if (!device::GeolocationSystemPermissionManager::GetInstance()) {
    device::GeolocationSystemPermissionManager::SetInstance(
        device::SystemGeolocationSourceApple::
            CreateGeolocationSystemPermissionManager());
  }
}

void SetUpMenuBar() {
  NSApplication* app = NSApplication.sharedApplication;
  NSString* name = NSProcessInfo.processInfo.processName;
  NSMenu* main = [[NSMenu alloc] initWithTitle:@""];
  NSMenu* application = Submenu(main, name);
  const std::vector<MenuItem>& menu = AppMenu();
  // The application's own application menu ("appMenu"), or zebkit's.
  const bool own = !menu.empty() && menu[0].role == "appMenu";
  if (own) {
    AddItems(application, menu[0].items);
  } else {
    [application addItem:NewMenuItem([@"About " stringByAppendingString:name],
                                     @selector(orderFrontStandardAboutPanel:),
                                     @"")];
    [application addItem:[NSMenuItem separatorItem]];
    NSMenuItem* services = NewMenuItem(@"Services", nullptr, @"");
    services.submenu = ServicesMenu();
    [application addItem:services];
    [application addItem:[NSMenuItem separatorItem]];
    [application addItem:NewMenuItem([@"Hide " stringByAppendingString:name],
                                     @selector(hide:), @"h")];
    NSMenuItem* others =
        NewMenuItem(@"Hide Others", @selector(hideOtherApplications:), @"h");
    others.keyEquivalentModifierMask =
        NSEventModifierFlagOption | NSEventModifierFlagCommand;
    [application addItem:others];
    [application addItem:NewMenuItem(@"Show All",
                                     @selector(unhideAllApplications:), @"")];
    [application addItem:[NSMenuItem separatorItem]];
    [application addItem:NewMenuItem([@"Quit " stringByAppendingString:name],
                                     @selector(terminate:), @"q")];
  }

  if (menu.size() == (own ? 1u : 0u)) {
    // Text fields in pages and in zebkit.ui take these from the menu.
    NSMenu* edit = Submenu(main, @"Edit");
    [edit addItem:NewMenuItem(@"Undo", @selector(undo:), @"z")];
    [edit addItem:NewMenuItem(@"Redo", @selector(redo:), @"Z")];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItem:NewMenuItem(@"Cut", @selector(cut:), @"x")];
    [edit addItem:NewMenuItem(@"Copy", @selector(copy:), @"c")];
    [edit addItem:NewMenuItem(@"Paste", @selector(paste:), @"v")];
    NSMenuItem* paste_plain =
        NewMenuItem(@"Paste and Match Style", @selector(pasteAndMatchStyle:), @"v");
    paste_plain.keyEquivalentModifierMask =
        NSEventModifierFlagOption | NSEventModifierFlagShift | NSEventModifierFlagCommand;
    [edit addItem:paste_plain];
    [edit addItem:NewMenuItem(@"Select All", @selector(selectAll:), @"a")];
    NSMenu* window = Submenu(main, @"Window");
    [window addItem:NewMenuItem(@"Minimize", @selector(performMiniaturize:), @"m")];
    [window addItem:NewMenuItem(@"Zoom", @selector(performZoom:), @"")];
    [window addItem:NewMenuItem(@"Close", @selector(performClose:), @"w")];
    app.windowsMenu = window;
  } else {
    for (size_t i = own ? 1 : 0; i < menu.size(); ++i) {
      const MenuItem& item = menu[i];
      NSMenu* submenu = Submenu(main, base::SysUTF8ToNSString(item.title));
      AddItems(submenu, item.items);
      if (item.title == "Window")
        app.windowsMenu = submenu;
    }
  }
  app.mainMenu = main;
}

namespace {

struct Attached {
  base::WeakPtr<zebkit_view> parent;
  NSView* __strong view = nil;
  // In an NSView of the application's, not another view's window.
  bool native = false;
  // True when attached underneath the parent's page (attachedOrder: "below").
  bool below = false;
  bool visible = true;
  gfx::Rect bounds;
  gfx::Rect clip;
  float corner_radii[4] = {0, 0, 0, 0};
  int32_t z_index = 0;
  uint64_t order_seq = 0;
};

uint64_t g_next_order_seq = 0;

std::map<const zebkit_view*, Attached>& AttachedViews() {
  return AttachedViewsOf<Attached>();
}

std::map<const zebkit_view*, int>& BatchDepths() {
  static base::NoDestructor<std::map<const zebkit_view*, int>> depths;
  return *depths;
}

SkColor SafeRwhvColor(SkColor color) {
  return SkColorGetA(color) == SK_AlphaOPAQUE ? color : SK_ColorTRANSPARENT;
}

void EnsureParentTransparent(zebkit_view* parent) {
  if (!parent || !parent->web_contents())
    return;
  parent->web_contents()->SetPageBaseBackgroundColor(SK_ColorTRANSPARENT);
  if (content::RenderWidgetHostView* rwhv =
          parent->web_contents()->GetRenderWidgetHostView()) {
    rwhv->SetBackgroundColor(SK_ColorTRANSPARENT);
  }
}

void RestoreParentBackgroundIfNoUnderlay(zebkit_view* parent) {
  if (!parent || !parent->window() || !parent->web_contents())
    return;
  if (HasAttachedBelowWindow(parent->window()))
    return;
  const std::optional<SkColor>& bg = parent->window()->options().background;
  parent->web_contents()->SetPageBaseBackgroundColor(bg);
  if (content::RenderWidgetHostView* rwhv =
          parent->web_contents()->GetRenderWidgetHostView()) {
    rwhv->SetBackgroundColor(bg ? SafeRwhvColor(*bg) : SK_ColorWHITE);
  }
}

// @bounds, from the top left of @container (or @parent_page within @container),
// in Cocoa's coordinates, which start at the bottom left when not flipped.
NSRect Frame(NSView* container, const gfx::Rect& bounds) {
  const CGFloat height = container.bounds.size.height;
  return NSMakeRect(bounds.x(),
                    container.isFlipped ? bounds.y()
                                        : height - bounds.y() - bounds.height(),
                    bounds.width(), bounds.height());
}

NSRect FrameInContainer(NSView* container, NSView* parent_page, const gfx::Rect& bounds) {
  if (parent_page && parent_page.superview == container) {
    const NSRect pframe = parent_page.frame;
    const CGFloat x = NSMinX(pframe) + bounds.x();
    const CGFloat y = container.isFlipped
                          ? NSMinY(pframe) + bounds.y()
                          : NSMaxY(pframe) - bounds.y() - bounds.height();
    return NSMakeRect(x, y, bounds.width(), bounds.height());
  }
  return Frame(container, bounds);
}

void ApplyAttachedMask(const Attached& entry) {
  NSView* page = entry.view;
  if (!page)
    return;
  const bool has_clip = !entry.clip.IsEmpty();
  const float tl = std::max(0.0f, entry.corner_radii[0]);
  const float tr = std::max(0.0f, entry.corner_radii[1]);
  const float br = std::max(0.0f, entry.corner_radii[2]);
  const float bl = std::max(0.0f, entry.corner_radii[3]);
  const bool has_radii = tl > 0.0f || tr > 0.0f || br > 0.0f || bl > 0.0f;

  if (!has_clip && !has_radii) {
    if (page.layer) {
      page.layer.mask = nil;
      page.layer.cornerRadius = 0;
      page.layer.masksToBounds = NO;
    }
    return;
  }

  page.wantsLayer = YES;
  if (!has_clip && tl == tr && tr == br && br == bl) {
    page.layer.mask = nil;
    page.layer.cornerRadius = tl;
    page.layer.masksToBounds = YES;
    return;
  }

  CGRect rect = page.bounds;
  if (has_clip) {
    const CGFloat y = page.isFlipped
                          ? entry.clip.y()
                          : NSHeight(page.bounds) - entry.clip.y() - entry.clip.height();
    rect = CGRectMake(entry.clip.x(), y, entry.clip.width(), entry.clip.height());
  }

  CAShapeLayer* mask = [CAShapeLayer layer];
  if (CGRectGetWidth(rect) <= 0 || CGRectGetHeight(rect) <= 0) {
    CGPathRef empty = CGPathCreateWithRect(CGRectZero, nullptr);
    mask.path = empty;
    CGPathRelease(empty);
    page.layer.cornerRadius = 0;
    page.layer.masksToBounds = NO;
    page.layer.mask = mask;
    return;
  }

  if (!has_radii) {
    CGPathRef path = CGPathCreateWithRect(rect, nullptr);
    mask.path = path;
    CGPathRelease(path);
    page.layer.cornerRadius = 0;
    page.layer.masksToBounds = NO;
    page.layer.mask = mask;
    return;
  }

  // CSS border-radius proportional clamping against rect dimensions.
  float r_tl = page.isFlipped ? bl : tl;
  float r_tr = page.isFlipped ? br : tr;
  float r_br = page.isFlipped ? tr : br;
  float r_bl = page.isFlipped ? tl : bl;
  const float w = static_cast<float>(CGRectGetWidth(rect));
  const float h = static_cast<float>(CGRectGetHeight(rect));
  float f = 1.0f;
  if (r_tl + r_tr > w && r_tl + r_tr > 0.0f) f = std::min(f, w / (r_tl + r_tr));
  if (r_bl + r_br > w && r_bl + r_br > 0.0f) f = std::min(f, w / (r_bl + r_br));
  if (r_tl + r_bl > h && r_tl + r_bl > 0.0f) f = std::min(f, h / (r_tl + r_bl));
  if (r_tr + r_br > h && r_tr + r_br > 0.0f) f = std::min(f, h / (r_tr + r_br));
  r_tl *= f;
  r_tr *= f;
  r_br *= f;
  r_bl *= f;

  // In non-flipped coordinates: maxY is visual top, minY is visual bottom.
  const CGFloat min_x = CGRectGetMinX(rect);
  const CGFloat max_x = CGRectGetMaxX(rect);
  const CGFloat min_y = CGRectGetMinY(rect);
  const CGFloat max_y = CGRectGetMaxY(rect);
  const CGFloat mid_x = (min_x + max_x) * 0.5;
  CGMutablePathRef path = CGPathCreateMutable();
  CGPathMoveToPoint(path, nullptr, mid_x, max_y);
  CGPathAddArcToPoint(path, nullptr, max_x, max_y, max_x, min_y, r_tr);
  CGPathAddArcToPoint(path, nullptr, max_x, min_y, min_x, min_y, r_br);
  CGPathAddArcToPoint(path, nullptr, min_x, min_y, min_x, max_y, r_bl);
  CGPathAddArcToPoint(path, nullptr, min_x, max_y, max_x, max_y, r_tl);
  CGPathCloseSubpath(path);
  mask.path = path;
  CGPathRelease(path);
  page.layer.cornerRadius = 0;
  page.layer.masksToBounds = NO;
  page.layer.mask = mask;
}

void RestackParentChildren(zebkit_view* parent) {
  if (!parent || !parent->web_contents())
    return;
  NSView* parent_page = parent->web_contents()->GetNativeView().GetNativeNSView();
  NSView* container = parent_page ? parent_page.superview : nil;
  if (!container) {
    NSWindow* pw = parent->window() ? parent->window()->native_window().GetNativeNSWindow() : nil;
    container = pw ? pw.contentView : nil;
  }
  if (!container)
    return;

  std::vector<const Attached*> below_entries;
  std::vector<const Attached*> above_entries;
  for (const auto& [child, entry] : AttachedViews()) {
    if (entry.native || entry.parent.get() != parent || !entry.view)
      continue;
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

  if (parent_page && parent_page.superview == container) {
    for (const Attached* entry : below_entries) {
      [container addSubview:entry->view
                 positioned:NSWindowBelow
                 relativeTo:parent_page];
    }
    NSView* anchor = parent_page;
    for (const Attached* entry : above_entries) {
      [container addSubview:entry->view
                 positioned:NSWindowAbove
                 relativeTo:anchor];
      anchor = entry->view;
    }
  } else {
    for (const Attached* entry : above_entries) {
      [container addSubview:entry->view
                 positioned:NSWindowAbove
                 relativeTo:nil];
    }
  }
}

}  // namespace

bool HasAttachedBelowWindow(const Window* window) {
  if (!window)
    return false;
  for (const auto& [child, entry] : AttachedViews()) {
    if (!entry.native && entry.below && entry.parent && entry.parent->window() == window)
      return true;
  }
  return false;
}

gfx::NativeView UnderlayGuestAt(Window* parent_window, const gfx::Point& point_in_content) {
  if (!parent_window)
    return gfx::NativeView();
  for (const gfx::Rect& overlay : parent_window->options().overlay_regions) {
    if (overlay.Contains(point_in_content))
      return gfx::NativeView();
  }
  std::vector<const Attached*> candidates;
  for (const auto& [child, entry] : AttachedViews()) {
    if (entry.native || !entry.below || !entry.visible || !entry.view || entry.view.hidden)
      continue;
    if (!entry.parent || entry.parent->window() != parent_window)
      continue;
    gfx::Rect active = entry.bounds;
    if (!entry.clip.IsEmpty()) {
      gfx::Rect clipped(entry.bounds.x() + entry.clip.x(),
                        entry.bounds.y() + entry.clip.y(),
                        entry.clip.width(), entry.clip.height());
      active.Intersect(clipped);
    }
    if (active.Contains(point_in_content))
      candidates.push_back(&entry);
  }
  if (candidates.empty())
    return gfx::NativeView();
  std::sort(candidates.begin(), candidates.end(),
            [](const Attached* a, const Attached* b) {
              if (a->z_index != b->z_index)
                return a->z_index > b->z_index;
              return a->order_seq > b->order_seq;
            });
  return gfx::NativeView(candidates.front()->view);
}

void UpdateAttachedOrder(zebkit_view* view) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || it->second.native || !it->second.parent || !it->second.view)
    return;
  const bool below = view->window() &&
                     view->window()->options().attached_order ==
                         WindowOptions::AttachedOrder::kBelow;
  if (it->second.below == below)
    return;
  zebkit_view* parent = it->second.parent.get();
  NSView* page = it->second.view;
  NSView* parent_page = parent->web_contents()
                            ? parent->web_contents()->GetNativeView().GetNativeNSView()
                            : nil;
  NSView* container = (parent_page && parent_page.superview)
                          ? parent_page.superview
                          : page.superview;
  if (!container)
    return;
  if (below && (!parent_page || parent_page.superview != container))
    return;
  if (page.superview != container) {
    page.autoresizingMask = container.isFlipped ? NSViewNotSizable : NSViewMinYMargin;
    page.frame = FrameInContainer(container, parent_page, it->second.bounds);
  }
  it->second.below = below;
  it->second.order_seq = ++g_next_order_seq;
  RestackParentChildren(parent);
  if (below)
    EnsureParentTransparent(parent);
  else
    RestoreParentBackgroundIfNoUnderlay(parent);
}

bool SetAttachedClip(zebkit_view* view, const gfx::Rect& clip) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.view)
    return false;
  it->second.clip = clip;
  ApplyAttachedMask(it->second);
  return true;
}

bool SetAttachedCornerRadii(zebkit_view* view,
                            float tl,
                            float tr,
                            float br,
                            float bl) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.view)
    return false;
  it->second.corner_radii[0] = tl;
  it->second.corner_radii[1] = tr;
  it->second.corner_radii[2] = br;
  it->second.corner_radii[3] = bl;
  ApplyAttachedMask(it->second);
  return true;
}

bool SetAttachedZIndex(zebkit_view* view, int32_t z_index) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || it->second.native || !it->second.parent)
    return false;
  it->second.z_index = z_index;
  it->second.order_seq = ++g_next_order_seq;
  RestackParentChildren(it->second.parent.get());
  return true;
}

void BeginAttachedBatch(zebkit_view* parent) {
  if (!parent)
    return;
  BatchDepths()[parent] += 1;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
}

void EndAttachedBatch(zebkit_view* parent) {
  if (!parent)
    return;
  auto it = BatchDepths().find(parent);
  if (it == BatchDepths().end() || it->second <= 0)
    return;
  it->second -= 1;
  if (it->second == 0)
    BatchDepths().erase(it);
  [CATransaction commit];
}

void ForgetAttachedBatch(const zebkit_view* parent) {
  if (!parent)
    return;
  auto it = BatchDepths().find(parent);
  if (it == BatchDepths().end())
    return;
  const int depth = it->second;
  BatchDepths().erase(it);
  for (int i = 0; i < depth; ++i)
    [CATransaction commit];
}

bool IsAttachedViewBelow(const zebkit_view* view) {
  auto it = AttachedViews().find(view);
  return it != AttachedViews().end() && !it->second.native && it->second.below;
}

bool AttachView(zebkit_view* view, zebkit_view* parent, const gfx::Rect& bounds) {
  if (!view || !parent || view == parent || !view->window() || !parent->window() ||
      !view->web_contents() || !parent->web_contents()) {
    return false;
  }
  if (view->offscreen_view_ || parent->offscreen_view_ ||
      view->window()->is_attached_as_inner() ||
      parent->window()->is_attached_as_inner() ||
      AttachedViews().contains(parent)) {
    return false;
  }
  const bool below = view->window()->options().attached_order ==
                     WindowOptions::AttachedOrder::kBelow;
  NSWindow* parent_window = parent->window()->native_window().GetNativeNSWindow();
  if (!parent_window) {
    // Without windows (--headless) there is nothing to be inside; the view
    // takes the size it is given, as it does inside a window.
    if (!zebkit_is_headless())
      return false;
    DetachViewNative(view, /*restore=*/false);
    DetachView(view, /*restore=*/false);
    Attached entry;
    entry.parent = parent->GetWeakPtr();
    entry.below = below;
    entry.visible = true;
    entry.bounds = bounds;
    entry.order_seq = ++g_next_order_seq;
    AttachedViews()[view] = std::move(entry);
    view->window()->ResizeContents(bounds.size());
    return true;
  }
  NSView* parent_page =
      parent->web_contents()->GetNativeView().GetNativeNSView();
  NSView* container = (parent_page && parent_page.superview)
                          ? parent_page.superview
                          : parent_window.contentView;
  if (!container)
    return false;
  if (below && (!parent_page || parent_page.superview != container))
    return false;

  DetachViewNative(view, /*restore=*/false);
  DetachView(view, /*restore=*/false);
  NSView* page = view->web_contents()->GetNativeView().GetNativeNSView();
  NSWindow* own_window = view->window()->native_window().GetNativeNSWindow();
  page.autoresizingMask = container.isFlipped ? NSViewNotSizable : NSViewMinYMargin;
  page.frame = FrameInContainer(container, parent_page, bounds);
  if (own_window && own_window != parent_window)
    [own_window orderOut:nil];
  Attached entry;
  entry.parent = parent->GetWeakPtr();
  entry.view = page;
  entry.native = false;
  entry.below = below;
  entry.visible = !page.hidden;
  entry.bounds = bounds;
  entry.order_seq = ++g_next_order_seq;
  AttachedViews()[view] = std::move(entry);
  RestackParentChildren(parent);
  if (below)
    EnsureParentTransparent(parent);
  return true;
}

void SetAttachedBounds(zebkit_view* view, const gfx::Rect& bounds) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.parent)
    return;
  it->second.bounds = bounds;
  if (!it->second.view) {
    view->window()->ResizeContents(bounds.size());
    return;
  }
  if (it->second.view.superview) {
    NSView* parent_page = it->second.parent->web_contents()
                              ? it->second.parent->web_contents()->GetNativeView().GetNativeNSView()
                              : nil;
    it->second.view.frame = FrameInContainer(it->second.view.superview, parent_page, bounds);
    ApplyAttachedMask(it->second);
  }
}

void ExportNativeWindowForView(zebkit_view* view,
                               base::OnceCallback<void(std::string)> done) {
  // macOS has no portals: zebkit_view_get_native_window() is its handle.
  std::move(done).Run(std::string());
}

zebkit_native_window NativeWindowForView(zebkit_view* view) {
  NSView* page = view->web_contents()->GetNativeView().GetNativeNSView();
  NSWindow* window = page.window;
  return window ? zebkit_native_window{ZEBKIT_NATIVE_WINDOW_APPKIT,
                                      reinterpret_cast<uintptr_t>((__bridge void*)window)}
                : zebkit_native_window{};
}

WindowOwner ViewWindowOwner(const zebkit_view* view) {
  if (view) {
    if (const Window* win = const_cast<zebkit_view*>(view)->window();
        win && win->is_attached_as_inner()) {
      return WindowOwner::kView;
    }
  }
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end())
    return WindowOwner::kEngine;
  return it->second.native ? WindowOwner::kApplication : WindowOwner::kView;
}

bool AttachViewNative(zebkit_view* view,
                      uintptr_t native_parent,
                      const gfx::Rect& bounds,
                      std::string* error) {
  if (zebkit_is_headless()) {
    *error =
        "the engine runs headless and the view has no window to parent; draw "
        "the page in your view with off-screen views (<zebkit/offscreen.h>)";
    return false;
  }
  if (!native_parent) {
    *error = "no window was given";
    return false;
  }
  if (view->offscreen_view_) {
    *error =
        "an off-screen view has no window to parent; its frames are the "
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
  NSView* container = (__bridge NSView*)reinterpret_cast<void*>(native_parent);
  NSView* page = view->web_contents()->GetNativeView().GetNativeNSView();
  if ([container isDescendantOf:page]) {
    *error = "the view's own page cannot be its parent";
    return false;
  }
  NSWindow* own_window = view->window()->native_window().GetNativeNSWindow();
  DetachView(view, /*restore=*/false);
  DetachViewNative(view, /*restore=*/false);
  page.autoresizingMask = container.isFlipped ? NSViewNotSizable : NSViewMinYMargin;
  [container addSubview:page positioned:NSWindowAbove relativeTo:nil];
  page.frame = Frame(container, bounds);
  page.hidden = NO;
  if (container.window && container.window.visible && view->web_contents())
    view->web_contents()->UpdateWebContentsVisibility(content::Visibility::VISIBLE);
  if (own_window && own_window != container.window)
    [own_window orderOut:nil];
  Attached attached;
  attached.view = page;
  attached.native = true;
  attached.bounds = bounds;
  AttachedViews()[view] = std::move(attached);
  return true;
}

bool SetAttachedNativeBounds(zebkit_view* view, const gfx::Rect& bounds) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.native)
    return false;
  it->second.bounds = bounds;
  if (it->second.view.superview) {
    it->second.view.frame = Frame(it->second.view.superview, bounds);
    ApplyAttachedMask(it->second);
  }
  return true;
}

bool SetAttachedNativeSize(zebkit_view* view, const gfx::Size& size) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.native)
    return false;
  NSView* page = it->second.view;
  if (page.superview) {
    const NSRect frame = page.frame;
    page.frame = NSMakeRect(
        frame.origin.x,
        page.superview.isFlipped
            ? frame.origin.y
            : NSMaxY(frame) - size.height(),
        size.width(), size.height());
    it->second.bounds.set_size(size);
    ApplyAttachedMask(it->second);
  }
  return true;
}

bool SetAttachedNativeVisible(zebkit_view* view, bool visible) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.native)
    return false;
  it->second.visible = visible;
  it->second.view.hidden = !visible;
  return true;
}

bool FocusAttachedNative(zebkit_view* view) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.native)
    return false;
  [it->second.view.window makeFirstResponder:it->second.view];
  return true;
}

bool DetachViewNative(zebkit_view* view, bool restore) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end() || !it->second.native)
    return false;
  NSView* page = it->second.view;
  [page removeFromSuperview];
  AttachedViews().erase(it);
  if (page.layer) {
    page.layer.mask = nil;
    page.layer.cornerRadius = 0;
    page.layer.masksToBounds = NO;
  }
  page.hidden = NO;
  NSWindow* own_window = view->window() ? view->window()->native_window().GetNativeNSWindow() : nil;
  if (own_window && view->web_contents()) {
    [own_window.contentView addSubview:page];
    page.frame = own_window.contentView.bounds;
    page.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    if (restore)
      [own_window makeKeyAndOrderFront:nil];
    else
      [own_window orderOut:nil];
  }
  return true;
}

void ForgetAttachedNative(zebkit_view* view) {
  // DetachView(), which the closing view calls too, forgets it here.
}

void SetAttachedVisible(zebkit_view* view, bool visible) {
  auto it = AttachedViews().find(view);
  if (it != AttachedViews().end() && it->second.parent) {
    it->second.visible = visible;
    if (it->second.view)
      it->second.view.hidden = !visible;
  }
}

void DetachView(zebkit_view* view, bool restore) {
  auto it = AttachedViews().find(view);
  if (it == AttachedViews().end())
    return;
  base::WeakPtr<zebkit_view> old_parent = it->second.parent;
  const bool was_below = !it->second.native && it->second.below;
  NSView* page = it->second.view;
  [page removeFromSuperview];
  AttachedViews().erase(it);
  if (was_below && old_parent)
    RestoreParentBackgroundIfNoUnderlay(old_parent.get());
  if (page) {
    if (page.layer) {
      page.layer.mask = nil;
      page.layer.cornerRadius = 0;
      page.layer.masksToBounds = NO;
    }
    page.hidden = NO;
    NSWindow* own_window = view->window() ? view->window()->native_window().GetNativeNSWindow() : nil;
    if (own_window && view->web_contents()) {
      [own_window.contentView addSubview:page];
      page.frame = own_window.contentView.bounds;
      page.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      if (restore)
        [own_window makeKeyAndOrderFront:nil];
      else
        [own_window orderOut:nil];
    }
  }
}

void CloseViewsAttachedTo(zebkit_view* parent) {
  // A view in an NSView of the application's stays (zebkit.h).
  CloseAttachedViewsOf<Attached>(parent, [](const Attached& attached) { return !attached.native; });
}

void RegisterApplication() {
  // Before anything has made another NSApplication.
  [ZebkitApplication sharedApplication];
  CHECK([NSApp isKindOfClass:[ZebkitApplication class]]);
}

base::FilePath ResourcePackPath() {
  NSString* path = [base::apple::FrameworkBundle() pathForResource:@"zebkit"
                                                            ofType:@"pak"];
  return base::FilePath(path.fileSystemRepresentation);
}

void SetUpViews() {
  if (!views::ViewsDelegate::GetInstance())
    static base::NoDestructor<ViewsDelegate> delegate;
  if (!views::LayoutProvider::Get())
    static base::NoDestructor<views::LayoutProvider> layout;
}

bool CanMacWindowHostSheet(NSWindow* window) {
  return window && window.visible &&
         (window.styleMask & NSWindowStyleMaskTitled) &&
         window.level == NSNormalWindowLevel;
}

base::OnceClosure PresentMacAlert(
    NSAlert* alert,
    NSWindow* parent,
    base::OnceCallback<void(NSModalResponse)> on_end) {
  struct State {
    base::OnceCallback<void(NSModalResponse)> on_end;
    bool cancelled = false;
    bool running_modal = false;
  };
  auto state = std::make_shared<State>();
  state->on_end = std::move(on_end);
  if (CanMacWindowHostSheet(parent)) {
    [alert beginSheetModalForWindow:parent
                  completionHandler:^(NSModalResponse response) {
                    if (state->cancelled || !state->on_end)
                      return;
                    std::move(state->on_end).Run(response);
                  }];
    __weak NSWindow* weak_window = parent;
    __weak NSAlert* weak_alert = alert;
    return base::BindOnce(^{
      state->cancelled = true;
      state->on_end.Reset();
      NSAlert* shown = weak_alert;
      NSWindow* host = weak_window;
      if (shown && host)
        [host endSheet:shown.window returnCode:NSModalResponseAbort];
    });
  }
  __weak NSWindow* weak_parent = parent;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(^{
        if (state->cancelled || !state->on_end)
          return;
        NSWindow* p = weak_parent;
        alert.window.level =
            p ? std::max<NSInteger>(p.level + 1, NSModalPanelWindowLevel)
              : NSModalPanelWindowLevel;
        state->running_modal = true;
        NSModalResponse response;
        {
          base::CurrentThread::ScopedAllowApplicationTasksInNativeNestedLoop allow;
          response = [alert runModal];
        }
        state->running_modal = false;
        if (state->cancelled || !state->on_end)
          return;
        std::move(state->on_end).Run(response);
      }));
  return base::BindOnce(^{
    state->cancelled = true;
    state->on_end.Reset();
    if (state->running_modal)
      [NSApp stopModalWithCode:NSModalResponseAbort];
  });
}

namespace {

bool HasCustomAppMenuShortcut(const std::vector<MenuItem>& items,
                              ui::KeyboardCode key_code,
                              int modifiers) {
  if (key_code < ui::VKEY_A || key_code > ui::VKEY_Z)
    return false;
  const char expected_key = static_cast<char>('a' + (key_code - ui::VKEY_A));
  for (const MenuItem& item : items) {
    if (!item.items.empty()) {
      if (HasCustomAppMenuShortcut(item.items, key_code, modifiers))
        return true;
      continue;
    }
    if (item.separator || !item.enabled || !item.role.empty() ||
        item.id.empty() || item.key.size() != 1) {
      continue;
    }
    if (base::ToLowerASCII(item.key[0]) == expected_key &&
        item.modifiers == modifiers) {
      return true;
    }
  }
  return false;
}

ui::KeyboardCode ResolveMacCommandKeyCode(
    const input::NativeWebKeyboardEvent& event) {
  if (event.windows_key_code >= ui::VKEY_A &&
      event.windows_key_code <= ui::VKEY_Z) {
    return static_cast<ui::KeyboardCode>(event.windows_key_code);
  }
  NSEvent* ns_event = event.os_event.Get();
  if (!ns_event || ns_event.type != NSEventTypeKeyDown)
    return ui::VKEY_UNKNOWN;
  NSString* chars = [ns_event charactersIgnoringModifiers];
  if (chars.length != 1)
    return ui::VKEY_UNKNOWN;
  const unichar ch = [chars characterAtIndex:0];
  if (ch >= 'a' && ch <= 'z')
    return static_cast<ui::KeyboardCode>(ui::VKEY_A + (ch - 'a'));
  if (ch >= 'A' && ch <= 'Z')
    return static_cast<ui::KeyboardCode>(ui::VKEY_A + (ch - 'A'));
  return ui::VKEY_UNKNOWN;
}

bool TryPerformMacMenuKeyEquivalent(NSEvent* ns_event) {
  static bool dispatching = false;
  if (dispatching || !ns_event || ns_event.type != NSEventTypeKeyDown ||
      !NSApp.mainMenu) {
    return false;
  }
  struct ScopedFlag {
    bool* flag;
    ~ScopedFlag() { *flag = false; }
  } guard{&dispatching};
  dispatching = true;
  return [NSApp.mainMenu performKeyEquivalent:ns_event] == YES;
}

}  // namespace

bool DispatchUnhandledMacKey(content::WebContents* source,
                             const input::NativeWebKeyboardEvent& event) {
  if (event.GetType() != blink::WebInputEvent::Type::kRawKeyDown ||
      event.skip_if_unhandled) {
    return false;
  }
  const int mods = event.GetModifiers();
  const bool cmd = (mods & blink::WebInputEvent::kMetaKey) != 0;
  const bool ctrl = (mods & blink::WebInputEvent::kControlKey) != 0;
  const bool shift = (mods & blink::WebInputEvent::kShiftKey) != 0;
  const bool alt = (mods & blink::WebInputEvent::kAltKey) != 0;
  const int menu_mods = (shift ? kMenuShift : 0) | (alt ? kMenuAlt : 0) |
                        (ctrl ? kMenuCtrl : 0);

  const ui::KeyboardCode key_code = ResolveMacCommandKeyCode(event);
  if (cmd && !ctrl && source && !HasCustomAppMenuShortcut(AppMenu(), key_code, menu_mods)) {
    if (!shift && !alt) {
      switch (key_code) {
        case ui::VKEY_C:
          source->Copy();
          return true;
        case ui::VKEY_X:
          source->Cut();
          return true;
        case ui::VKEY_V:
          source->Paste();
          return true;
        case ui::VKEY_A:
          source->SelectAll();
          return true;
        case ui::VKEY_Z:
          source->Undo();
          return true;
        default:
          break;
      }
    } else if (shift && !alt && key_code == ui::VKEY_Z) {
      source->Redo();
      return true;
    } else if (shift && alt && key_code == ui::VKEY_V) {
      source->PasteAndMatchStyle();
      return true;
    }
  }

  return TryPerformMacMenuKeyEquivalent(event.os_event.Get());
}

}  // namespace zebkit
