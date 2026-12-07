# Unreleased: on `main` since 0.8.0

**A draft.** Draft release notes on `main` since 0.8.0 (`git log v0.8.0..main`); `scripts/bump-version.sh` drops this paragraph when cutting the release.

Fixes macOS `ZEBKIT_EMBED_UNDERLAY` `[parent_page superview]` attachment and parent background restoration on detach, guards Linux session D-Bus dock signaling when no session bus is connected, and resolves correctness, lifetime, and hardening defects across embedding, windowing, PDF handling, Host JS, language bindings, and tests.

## Changes

### Embedding & Windowing
- **macOS `ZEBKIT_EMBED_UNDERLAY`:** Fixed attaching to `container = [parent_page superview]` instead of assuming `window.contentView`, eliminating the silent fallback to `NSWindowAbove` when intermediate superviews exist; fail cleanly (`AttachView` returns `false`) if the parent page is not mounted.
- **Underlay Background & Hit-Testing:** Restored parent `WebContents` / `RenderWidgetHostView` background colors and input targeters across macOS, Linux Views/Aura, and Win32 when the last underlay detaches or switches to `attachedOrder: "above"`, and enforced clip bounds, per-corner `CAShapeLayer` masks, sibling `z_index` ordering, `kAbove` overlay priority in `hitTest:`, and `movable: false` drag gating.
- **Iframe Slot (`ZEBKIT_EMBED_FRAME`) Lifecycle:** Fixed `Window::Close()` outer frame lookup (`GetOuterWebContentsFrame()` rather than `->GetParent()`), Shadow DOM iframe lookup, safe JSON string escaping, pending frame attach cancellation callbacks (`CancelPendingFrameEmbed`), and duplicate/cyclic slot guards.
- **Window, Context Menu & Linux Dock D-Bus:** Tracked explicit `position_specified` so unrelated `set_window()` updates do not snap user-moved windows back; fixed runtime macOS toolbar/controls updates, fullscreen exit restoration, caption button layout width, Win32 `WS_EX_LAYERED` redraw, `popupWindowOptions` frame/position validation, context menu fallback guarantees, and Linux D-Bus dock signaling (`dock_linux.cc`: connect and verify session bus readiness on the D-Bus thread before `ExportedObject::SendSignal` and remove the stale static `ExportedObject*` pointer so missing session D-Bus environments do not `SIGABRT`).

### PDF Subsystem
- **Page `openFile()` Authorization & Hardening:** Eliminated the `openFile()` TOCTOU gap via atomic global `"open"` before-hook verification in `OpenFileForPage` with `"fromPage": true`, `"origin"`, and `"path"` rewrite support; rejected NUL bytes and non-regular files; enforced per-owner open document caps; and supported `openFile` in `viewer.cc`.
- **Page Cache & Reentrancy Safety:** Prevented `page_cache` / `FPDF_TEXTPAGE` use-after-free across mutations and layer hooks (`PageCacheClearGuard`, `page_cache_generation` reload checks, `closing` guards, null `zebkit_pdf*` checks, and acquire/release atomic hook ordering).
- **Redaction, Rendering, Appearance & Interchange:** Normalized inverted redaction rects, preserved transparent fills when `fill == 0`, invalidated OCR caches on `redact`/`flatten`/`rotate`, passed `ZEBKIT_CANVAS_UNPREMULTIPLIED` to layer wrappers, fixed redact dash spacing, preserved ExtGState `/BM` across appearance regeneration and XFDF round-trips, protected font hooks with `PdfiumLock()`, and prevented `custom` metadata from overriding standard `/Info` keys (including `Trapped`).

### Host JS, Services & Language Bindings
- **Host JS (`zebkit-js`) & Services:** Exposed `zebkit.EMBED`, `EMBED_CAP`, `EMBED_LAYOUT`, `embedCapabilities`, `View.embed*` helpers, and boolean return from `view.attach()`; tracked `Finished` eval records across script teardown; and guarded `zebkit_image_encode` pixel dimensions against overflow.
- **Rust, Go & Python Bindings:** Fixed `NetworkStream`, `Library`, and `Request` drop/cancellation edge cases, empty JS library function name checks, `Request` thread-safe 404 completion, `PdfHooks` cleanup on registration failure, `MediaTap` retirement/thread checks, Rust `save_with` (`no_security`) + `hook_kind_with` + `encode_image` bounds, Go `EmbedCap*`/`EmbedLayout*` constants, and Python `View.embed_attach` callback lifetime plus storing `Script._idle` `ctypes` callbacks in `_Alive()` instead of `set()` to avoid Python 3.13 `TypeError: unhashable type`.

| Archive | System | Unpacked | `.tar.xz` |
|---|---|---:|---:|
| **To fill at release** | | | |

**To fill at release**: the suite's counts
