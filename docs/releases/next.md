# Unreleased changes since 0.8.1

**A draft.** These changes include local work pending
integration and are not part of any published package.

## Changes

- Original zebkit code, including the bindings and tools, now uses
  Apache-2.0. Earlier releases and third-party components keep their
  existing licenses. See [Licensing](../LICENSING.md).
- Linux builders can target AArch64 with `slim-linux-arm64`.
- [Browser contexts](../API.md) can keep separate accounts across restarts.
  Pass `{"storage":{"mode":"persistent","name":"account-a"}}` to
  `zebkit_context_new_with_options` with a permanent user data directory
  and an available cookie encryption key. Wait for `zebkit_context_close_async`
  to finish before reopening the same name. The no-argument constructor
  still creates an in-memory context. Rust, Go, Python and host JavaScript
  expose both operations.
- Startup settings accept custom Chromium arguments and optional User-Agent
  Client Hints metadata. Exposing the minimal `window.chrome.runtime` object
  requires an explicit opt-in.
- Hosts can opt into Hook logging, the viewer and document-scoped tools.
  The native diagnostics ABI is experimental. MCP clients can attach to
  paired applications using local transports.
- On macOS, the sandbox launcher can still resolve the user data directory
  after the default profile closes. See [macOS setup](../MACOS.md#persistent-contexts)
  for external hosts.
- On Windows, RTSP publishers send RTCP BYE for each stream before closing
  the transport.
