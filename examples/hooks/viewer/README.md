# Hook Viewer (standalone example)

Open [hook_viewer.html](../../../src/engine/resources/hook_viewer.html)
directly in a browser to explore sample events or load a local JSONL trace via
**Open JSONL** (everything stays local; nothing is uploaded).
[extension/log.jsonl](../extension/log.jsonl) provides a minimal one-line
sample.

## Tailing a live log file

From the repository root, run the standard-library Python server against any
JSONL file your application appends to:

```sh
python3 examples/hooks/viewer/serve.py examples/hooks/extension/log.jsonl
```

The server binds a random IPv4 loopback port and opens a private URL in your
default browser (pass `--no-open` to print the URL instead; keep it private and
stop with `Ctrl+C`). The UI supports full-text search, process filtering, row
inspection, pause/resume, and **Export matches** in input order. Opening a
local file ends live tailing in that tab, and reloading clears the in-memory
session token; reopen the printed URL to reconnect.

## Log format and limits

- **Schema:** UTF-8 JSON lines with numeric `ts_us` (Unix microseconds) and
  non-empty `process` (max 64 characters) and `topic` strings. Other fields are
  optional; durations use microseconds.
- **Retention & paging:** keeps the latest 5,000 records or 4 MiB of input text
  (whichever hits first), paginating 100 rows per page. Lines exceeding 64 KiB
  or failing JSON parsing are counted as invalid.
- **File tailing:** reads up to 256 KiB per poll and waits for trailing
  newlines. Truncation resets the cursor; restart the server after log rotation
  or file replacement.
- **Privacy:** fields are rendered verbatim, so scrub secrets before sharing
  logs or exporting matches. The standalone viewer provides read-only log
  inspection only (no page control, plugin loading, or filesystem browsing) and
  does not implement the `zebkit-run` flags in
  [RFC 261230-01](../../../docs/rfc/261230-01-hook.md).
