# Hook RFC examples

These examples accompany [RFC 261230-01](../../docs/rfc/261230-01-hook.md).
The [browser](browser/monitor.mjs), [renderer diagnostics](diagnostics/metrics.mjs)
and [host grants](host/expose.mjs) use the current engine API.
Combine `--hook=examples/hooks/diagnostics` with `--hook-ui` to inspect
per-renderer frame and worker counts.

Run `zebkit-run --hook=examples/hooks/browser --hook-ui=no-open https://example.com`
to follow [browser events](browser/monitor.mjs). Use `--hook-log=events.jsonl`
to save a session and `zebkit-run --hook-replay=events.jsonl` to open it later.
The [Linux host adapter](host/paired.py) pairs one local MCP child with an
existing view. The [draft example](host/draft.py) grants one application
command without granting page access. See the [host protocol](../../docs/MCP.md#attach-to-an-application).

Choose `telemetry` for navigation outcomes and event counts, `interactive`
for reading and operating a page, or `custom` for an explicit tool list.
The engine rejects `full` until hook delegation is available.

- [Host application](host/expose.mjs) grants the exact [custom policy](host/assistant.json) to one document. The app supplies the confirmation UI. Clicks require approval.
- [Plugin manifest](extension/hook.json) and [renderer module](extension/renderer.mjs) illustrate the proposed JS callbacks. The optional WASM adapter is not included. [Log record](extension/log.jsonl) shows the internal JSONL format before filtering for subscribers.
- [Hook Viewer](viewer/README.md) opens JSONL logs locally or follows an existing file in a browser.
- [Native plugin prototype](native/README.md) includes a Linux x86-64 browser diagnostic module and a standalone test host. Run `sh examples/hooks/native/verify.sh` from the repository root on Linux x86-64 to check the candidate ABI without building Chromium.
