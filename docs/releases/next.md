# Unreleased: on `main` since 0.8.1

Changes accumulated on `main` since the 0.8.1 release; nothing here is part of
a published archive, crate, or wheel until the next release is cut.

## Changes

### Licensing
- **Apache-2.0 for original zebkit code:** Original zebkit sources, bindings,
  tools, and build scripts are now licensed under Apache-2.0. Earlier releases
  (including 0.8.1) and third-party components (Chromium, FFmpeg, etc.) keep
  their existing licenses; see [Licensing](../LICENSING.md).

### Engine & API
- **Persistent browser contexts:** Added `zebkit_context_new_with_options()`
  and `zebkit_context_close_async()` (with matching Rust, Go, Python, and host
  JS bindings) so one engine process can keep isolated named accounts on disk
  under `<user-data-dir>/Contexts/<name>/` across restarts while leaving
  `zebkit_context_new()` in-memory. See
  [Independent browser contexts](../API.md#independent-browser-contexts).
- **Startup customization:** `zebkit_init_with_settings()` and CLI launch paths
  now accept custom Chromium arguments (`args`, `ignoreDefaultArgs`,
  `ZEBKIT_ARGS`), engine-wide User-Agent Client Hints (`userAgentMetadata`),
  and an opt-in `chromeRuntime` surface (all off by default).

### Hooks & MCP
- **Opt-in plugin & diagnostic infrastructure:** Added `zebkit-run` hook
  loading, bounded JSONL diagnostic logging, a local read-only Hook Viewer,
  hot reload, renderer/worker lifecycle diagnostics, Blink WebIDL catalog
  export, and an experimental Linux x86-64 native diagnostics ABI. See
  [Browser plugins and diagnostic logs](../API.md#browser-plugins-and-diagnostic-logs).
- **Application-attached MCP:** `zebkit-mcp --attach` can pair with a running
  host over Unix sockets or Windows named pipes, scoped to document grants
  created via `zebkit_view_expose()`. See
  [Attach to an application](../MCP.md#attach-to-an-application).

### Platform & Build
- **Linux ARM64 cross-build:** Added the `slim-linux-arm64` build profile and
  FFmpeg configuration for AArch64 targets.
- **macOS service path resolution:** Resolved network and storage sandbox root
  paths via `PathService` instead of dereferencing the default `Profile`,
  preventing shutdown races when a launcher thread outlives the default
  context. See [macOS persistent contexts](../MACOS.md#persistent-contexts).
- **Windows RTSP teardown:** `zebkit_ffmpeg` RTSP publishers now send RTCP BYE
  for each stream before closing the transport on Windows.
