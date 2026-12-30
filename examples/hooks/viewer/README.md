# Hook Viewer

Open [the viewer](../../../src/engine/resources/hook_viewer.html) in a browser to explore eight illustrative events.
Choose **Open JSONL** to inspect a local log without uploading it. The
[example log](../extension/log.jsonl) contains one event.

## Follow a file

From the repository root, run
`python3 examples/hooks/viewer/serve.py examples/hooks/extension/log.jsonl`.
Replace the last argument with a regular file that your application appends to.
The sample uses only the Python 3 standard library. It listens on an ephemeral
IPv4 loopback port and asks the system browser to open a private link.
Use `--no-open` to print that link instead. Keep the link private.
Stop the service with Ctrl+C.

Search any field, filter by process, select a row to inspect the full record,
or pause and resume polling. **Export matches** downloads retained matches in
input order. Opening a local file ends live mode in that tab. Reopen the private
link to reconnect. Reloading the page clears the in-memory credential.

## Input and limits

- Each UTF-8 JSON line needs a numeric `ts_us` timestamp in Unix microseconds
  and nonempty `process` and `topic` strings. The process name is limited to
  64 characters. Other fields are optional. Durations use microseconds.
- The viewer retains the latest 5,000 records or 4,194,304 input text code
  units, whichever fills first. Lines longer than 65,536 code units and
  malformed records count as invalid. It displays 100 rows per page.
- The server reads one open file in chunks of up to 256 KiB. Live mode waits
  for a newline. A shorter file resets the cursor. Restart the server after
  file rotation or rewriting an existing file.
- Only open logs you are allowed to inspect. The sample shows the supplied
  fields verbatim. Remove secrets before sharing a log or exporting matches.
  No page control, plugin loading or filesystem browsing is available.

This is a standalone example. The proposed zebkit-run options in the
[RFC](../../../docs/rfc/261230-01-hook.md) are not implemented by this sample.
