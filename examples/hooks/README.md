# Hook RFC examples

Examples accompanying [RFC 261230-01](../../docs/rfc/261230-01-hook.md).

## Working examples (current engine)

- **Browser plugin ([browser/monitor.mjs](browser/monitor.mjs)):** observes
  view creation and page events. Run with:
  ```sh
  zebkit-run --hook=examples/hooks/browser --hook-ui=no-open https://example.com
  ```
  Add `--hook-log=events.jsonl` to record a session, then replay it offline
  with `zebkit-run --hook-replay=events.jsonl`.
- **Renderer diagnostics ([diagnostics/metrics.mjs](diagnostics/metrics.mjs)):**
  run with `--hook=examples/hooks/diagnostics --hook-ui` to inspect
  per-renderer frame and worker lifecycle counts.
- **Host grants & MCP attach ([host/](host/)):**
  - [host/expose.mjs](host/expose.mjs) grants the custom policy in
    [host/assistant.json](host/assistant.json) to one document, with the host
    supplying click confirmation.
  - [host/paired.py](host/paired.py) runs a Linux local-socket adapter pairing
    one `zebkit-mcp --attach` child with an existing view.
  - [host/draft.py](host/draft.py) exposes a single Python business command
    (`profile: "custom"`, `tools: []`) without granting page access.
  - Supported profiles are `telemetry`, `interactive`, and `custom` (`full` is
    rejected until hook delegation lands). See
    [Attach to an application](../../docs/MCP.md#attach-to-an-application).
- **Hook Viewer ([viewer/README.md](viewer/README.md)):** standalone browser UI
  for opening or tailing JSONL logs locally.

## Prototypes & design illustrations

- **Native diagnostics ABI ([native/README.md](native/README.md)):** includes
  an experimental Linux x86-64 browser diagnostic module and a standalone ABI
  test host (`sh examples/hooks/native/verify.sh` runs without building
  Chromium).
- **Future renderer hooks ([extension/hook.json](extension/hook.json),
  [extension/renderer.mjs](extension/renderer.mjs),
  [extension/log.jsonl](extension/log.jsonl)):** illustrate the planned
  renderer JS callback shape and raw JSONL record format (the optional WASM
  adapter is omitted).
