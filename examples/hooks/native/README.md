# zebkit native plugin ABI prototype

This standalone host models the C ABI proposed in RFC 261230-01, section 6.3.
It runs without a Chromium build. The SDK header is experimental.

## Browser diagnostics on Linux x86-64

Build [diagnostics.c](diagnostics.c) with `cc -shared -fPIC diagnostics.c -o contexts.so`.
Run `zebkit-run --hook-native="$PWD/contexts.so" --hook-ui=no-open about:blank`.
The module logs view, frame and worker events. The engine accepts only an
explicit absolute path. Use trusted libraries and dependencies. They execute
inside the application process and remain loaded until exit.

During start, call `zkp_get_diagnostics` to obtain the table and subscribe
once. Return `ZKP_OK` to keep receiving events. A failure disables the
subscription and records the event name and numeric status in `plugin.error`.
The host log function accepts plain UTF-8 text, including an empty
`{NULL, 0}` slice. The JSONL payload is a string.

The browser provides the diagnostic table and logging. The compiler example
requires the standalone host. The Rust example uses only the root table.

## Run the checks

On Linux x86-64, run `sh verify.sh` from this directory. Install GCC, G++,
libasan, UBSan, binutils, Rust and Clang first. To select a specific Clang
binary, run `CLANG=/path/to/clang sh verify.sh`.

- The [candidate header](zebkit/plugin.h) forwards to the SDK definition of the root table and extensions.
- The [C and C++ example](example.c) queries the compiler extension, replaces sample input and releases instance state.
- The [Rust example](rust.rs) uses the base API to log a message. A production SDK should generate bindings from the same header and verify their layout.
- The [test host](host.c) implements the base API and the compiler extension for the three included plugins.
- The [layout checks](layout.c) verify structure sizes and field offsets on 64-bit targets.
- The [test script](verify.sh) prints two `PASS 65` lines and six `layout OK` lines. Each run also exercises 1,000 instance lifetimes per plugin on four threads. The second run enables ASan and UBSan on the standalone host and both C and C++ plugins. The Rust binary is unchanged.

## Limits

The tests simulate older and newer tables using one candidate header.
They do not cover compatibility between released binaries, engine CFI and
sandbox policies, engine worker teardown, Blink members, value handles or
runtime loading on other platforms.
