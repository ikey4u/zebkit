#!/bin/sh
set -eu
cd "$(dirname "$0")"
src=$PWD
tmp=$(mktemp -d)
cleanup() {
    cd "$src"
    for name in c.so cpp.so rust.so host host-san; do
        if [ -f "$tmp/$name" ]; then unlink "$tmp/$name"; fi
    done
    rmdir "$tmp"
}
trap cleanup EXIT
bundled="$src/../../../upstream/chromium/src/third_party/llvm-build/Release+Asserts/bin/clang"
if [ -x "$bundled" ]; then : "${CLANG:=$bundled}"; else : "${CLANG:=clang}"; fi
cd "$tmp"
flags="-Wall -Wextra -Werror -fvisibility=hidden"
gcc -std=c11 $flags -fPIC -shared "$src/example.c" -o c.so
g++ -x c++ -std=c++17 $flags -fPIC -shared "$src/example.c" -o cpp.so
rustc --edition=2021 -Dwarnings --crate-type cdylib "$src/rust.rs" -o rust.so
for lib in c.so cpp.so rust.so; do
    test "$(nm -D --defined-only "$lib" | awk '{print $3}')" = zebkit_plugin_query_v1
done
gcc -std=c11 $flags "$src/host.c" -pthread -ldl -o host
./host
san="-fsanitize=address,undefined -fno-omit-frame-pointer"
gcc -std=c11 $flags $san -fPIC -shared "$src/example.c" -o c.so
g++ -x c++ -std=c++17 $flags $san -fPIC -shared "$src/example.c" -o cpp.so
gcc -std=c11 $flags $san -no-pie "$src/host.c" -pthread -ldl -o host-san
LD_PRELOAD="$(gcc -print-file-name=libasan.so)${LD_PRELOAD:+:$LD_PRELOAD}" \
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 ./host-san
for target in x86_64-linux-gnu aarch64-linux-gnu x86_64-pc-windows-msvc aarch64-pc-windows-msvc x86_64-apple-darwin arm64-apple-darwin; do
    "$CLANG" -target "$target" -std=c11 -Wall -Wextra -Werror -ffreestanding -fsyntax-only "$src/layout.c"
    echo "layout OK $target"
done
