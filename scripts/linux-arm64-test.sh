#!/usr/bin/env bash
# Cross-build the non-browser smoke tests and run them with qemu-user.
# The runtime is an extracted arm64 Linux root, not Chromium's link sysroot.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

[[ $# == 1 ]] || die "usage: scripts/linux-arm64-test.sh <arm64-runtime-root>"
runtime="$(caller_path "$1")"
package="$ZEBKIT_ROOT/out/blink/slim-linux-arm64/package"
clang="$SRC_DIR/third_party/llvm-build/Release+Asserts/bin/clang"
sysroot="$SRC_DIR/build/linux/debian_bullseye_arm64-sysroot"
[[ -f "$runtime/lib/ld-linux-aarch64.so.1" ]] || die "missing arm64 loader in $runtime"
[[ -f "$package/libzebkit.so.1" ]] || die "run scripts/package.sh slim-linux-arm64 first"
command -v qemu-aarch64 >/dev/null || die "install qemu-user first"
work="$(mktemp -d "$CACHE_DIR/arm64-test.XXXXXXXX")"
trap 'rm -rf "$work"' EXIT

for test in vendor services pdf media_roundtrip; do
    "$clang" --target=aarch64-linux-gnu --sysroot="$sysroot" --gcc-toolchain="$sysroot/usr" \
        -fuse-ld=lld -std=c11 -O1 -I"$package/include" "tests/engine/$test.c" \
        -L"$package" -l:libzebkit.so.1 -Wl,--allow-shlib-undefined -o "$work/$test"
done

run() {
    local test="$1"
    shift
    log "$test"
    qemu-aarch64 -L "$runtime" -E "LD_LIBRARY_PATH=$package" "$work/$test" "$@"
}

export ENGINE_TEST_STRICT=1
run vendor "$SRC_DIR/third_party/pdfium/testing/resources/fonts/ahem/Ahem.ttf"
run services
run pdf
run media_roundtrip tests/engine/pages/media/clip.webm "$work/encoded.mp4"
