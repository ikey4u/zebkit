# Native plugin ABI prototype

Standalone prototype and test harness for the experimental C ABI proposed in
[RFC 261230-01](../../../docs/rfc/261230-01-hook.md) (section 6.3). The
standalone suite runs without building Chromium.

## Browser diagnostics on Linux x86-64

Compile [diagnostics.c](diagnostics.c) and load it into `zebkit-run` with live
logging enabled:

```sh
cc -shared -fPIC diagnostics.c -o contexts.so
zebkit-run --hook-native="$PWD/contexts.so" --hook-ui=no-open about:blank
```

`--hook-native` accepts only an explicit absolute path. Load only trusted
libraries: they execute inside the application process with full privileges
(including static constructors before ABI negotiation) and remain loaded until
process exit.

During startup, the module calls `zkp_get_diagnostics` and subscribes once to
view, frame, and worker events. Returning `ZKP_OK` keeps the subscription
active; any other status unsubscribes it and records `plugin.error` with the
event name and status code. The host log helper accepts plain UTF-8 slices
(including `{NULL, 0}`) and stores the payload as a JSONL string.

## Standalone ABI checks

From this directory on Linux x86-64 (requires GCC, G++, ASan/UBSan, binutils,
Rust, and Clang; override Clang with `CLANG=/path/to/clang`):

```sh
sh verify.sh
```

What the directory contains:

- [zebkit/plugin.h](zebkit/plugin.h) — forwards to the experimental SDK header
  in `src/engine/include/zebkit/plugin.h`.
- [example.c](example.c) — C/C++ plugin exercising the compiler extension
  (standalone host only).
- [rust.rs](rust.rs) — minimal Rust plugin using only the root table.
- [host.c](host.c) — standalone host implementing the root table and compiler
  extension for all three plugins.
- [layout.c](layout.c) — struct size and field-offset checks across 64-bit
  targets.
- [verify.sh](verify.sh) — runs layout checks and two 65-check passes (each
  exercising 1,000 instance lifetimes per plugin across 4 threads), enabling
  ASan/UBSan on the C/C++ host and plugins in the second pass.

## Scope limits

These checks simulate older and newer tables against a single candidate header.
They do not verify cross-release binary compatibility, engine CFI or sandbox
interactions, worker teardown, Blink member dispatch, JS value handles, or
non-Linux platforms.
