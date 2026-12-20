# Building zebkit

The engine is Chromium's tree at the release `upstream.lock` pins, zebkit's
patches on it, zebkit's own code linked into it, and GN arguments from a
profile. Each step is one script; each does nothing when it is up to date.

## What it takes

- Linux x86-64 (Debian or Ubuntu), about 120 GB of disk for the tree and a
  build, and as much memory as there is: a link with ThinLTO wants tens of
  gigabytes. The reference machine has 24 cores and 94 GB; a full build
  takes a few hours there, a change in zebkit's own code minutes.
- Chromium's own tools do the rest: depot_tools (pinned in
  `upstream.lock`, never updated by itself), and the compiler, sysroot and
  Rust toolchain Chromium's `DEPS` pins. Nothing else is installed on the
  machine; caches go under `.cache/`.

## Linux

```sh
scripts/fetch-upstream.sh       # Chromium into upstream/chromium/src, patches applied
scripts/build.sh slim           # libzebkit.so.1 and zebkit-helper
scripts/package.sh slim         # out/blink/slim/package: what an application ships
scripts/engine-test.sh slim     # every layer of the API, from programs built against the package
```

- **`fetch-upstream.sh`** checks out the release without history (about
  30 GB), runs `gclient sync` when the pinned version changes, applies
  `patches/series` with `patch -p1`, and links `src/engine` into the tree as
  `//zebkit/engine`. A change of patches is applied file by file, without
  syncing again.
- **`build.sh <profile> [--configure-only] [targets...]`** runs `gn gen`
  with `profiles/_common.gn`, the profile it is based on (a line
  `# zebkit-base: <profile>`) and the profile, into
  `upstream/chromium/src/out/<profile>`, and builds with autoninja. The
  default targets are the engine and its helper.
- **`package.sh <profile>`** assembles `out/blink/<profile>/package`: the
  library, the helper, ICU's data, V8's snapshots, the resource pack
  trimmed to what the engine uses (`scripts/trim-pak.py`), SwiftShader
  with its Vulkan loader, and `include/`, every binary stripped
  (`PACKAGE_STRIP=0` keeps the symbols).

A package needs nothing on the target machine but what
`docs/reports/slim.md` lists: glibc 2.17 or newer and the libraries every
desktop has (X11, GLib, NSS, ALSA, D-Bus). `scripts/package.sh` refuses a
package that needs a newer glibc, and `scripts/glibc-test.sh` runs it on
CentOS 7's.

Linux arm64 can be cross-built on the same Linux x86-64 host. Install
Chromium's pinned arm64 sysroot, then use the arm64 release profile:

```sh
scripts/fetch-upstream.sh
python3 upstream/chromium/src/build/linux/sysroot_scripts/install-sysroot.py --arch=arm64
scripts/build.sh slim-linux-arm64
scripts/package.sh slim-linux-arm64    # out/blink/slim-linux-arm64/package
```

The profile keeps release optimization and ThinLTO, but disables the
x86-64-only packed relocation bootstrap and the x86-64 Chrome PGO profile
(and its CFI settings). FFmpeg's Linux arm64 configuration is checked in;
regenerate it after updating Chromium with
`FFMPEG_ONLY=linux-arm64 scripts/ffmpeg-config.sh`.

## macOS

On an Apple silicon Mac with full Xcode installed:

```sh
scripts/dist.sh release          # native engine and package into dist/release
scripts/example.sh macos-basic    # C embedding demo with Zebkit.framework
```

`slim-macos-native` uses the Mac's Xcode and disables the Linux-only ML
inliner and ThinLTO. `scripts/dist.sh debug` uses `slim-macos-native-dev`.

Release archives can still be cross-built on Linux; only Apple's SDK has
to come from a Mac. `docs/MACOS.md` has the steps:

```sh
scripts/macos-toolchain.sh MacOSX.sdk.tar.xz version.plist    # once
scripts/build.sh slim-macos
scripts/package.sh slim-macos                                 # out/blink/slim-macos/package/Zebkit.framework
```

`scripts/engine-test.sh slim-macos` runs on the Mac, against the package
copied there.

## Windows

Built on Linux, the same API: [docs/WINDOWS.md](WINDOWS.md).

## Profiles

| Profile | What it is |
|---|---|
| `slim` | The product: the engine as a library, without what an embedder does not need, optimized for speed where speed is spent (`docs/SIZE_AND_SPEED.md`) |
| `slim-linux-arm64` | `slim` cross-built for Linux aarch64, without x86-64 PGO, CFI or the x86-64 relocation bootstrap |
| `slim-macos` | `slim` for macOS on arm64; without PGO until Chromium's macOS profile is fetched |
| `slim-macos-native` | macOS on arm64 with installed Xcode, without ML inlining or ThinLTO |
| `slim-macos-native-dev` | The native macOS profile with debug information |
| `slim-windows` | `slim` for Windows x64, built on Linux (`docs/WINDOWS.md`) |
| `slim-windows-sandbox` | `zebkit_sandbox.lib` for the application's executable on Windows, without link-time optimization |
| `slim-speed` | `slim` compiled for speed: `-O2` throughout, no size-trained inliner; 7 to 11% less CPU at layout and on animated pages, 30 MiB larger, 20 to 50 MB more memory a page (`docs/SIZE_AND_SPEED.md`) |
| `slim-dev` | `slim` with debug information and without the link-time optimization pass, for debuggers and profilers (`mise run d`) |
| `baseline` | Chromium's content shell with its release defaults, the "before" of every measurement |

`profiles/_common.gn` supplies the defaults: an official release build,
not a component build, without symbols, with linker maps (for
`scripts/mapsize.py`), H.264 and AAC (`proprietary_codecs`), PDFium without
XFA forms or its own V8, and zebkit's configuration of FFmpeg. A new
profile is a new `.gn` file.

## Patches

`patches/series` is the list, in order. Each patch begins with what it does
and why. Numbering:

| Range | For |
|---|---|
| `1xxx` | Chromium for zebkit: size and speed (relocations, optimization levels by directory, V8), the engine in the build, PDFium additions, the shell's hooks for an embedder, FFmpeg's configuration |
| `0013`, `0014` | macOS: what upstream does not build without Dawn and without test support |

Every patch has to be carried to each Chromium release, so a build switch
in a profile is preferred to a patch wherever one exists.

## Testing

| Script | What it checks |
|---|---|
| `scripts/engine-test.sh <profile>` | What the engine exports; the libraries (`tests/engine/vendor.c`, `vendor.cc`), services, PDF, the C API, a page's `zebkit.*`, off-screen views and their frames in another process (`tests/engine/offscreen.c`, `examples/offscreen-host`; `ENGINE_TEST_SHOTS=<dir>` keeps their pictures), dialogs, printing to PDF and drag and drop from the C API and over CDP (`tests/engine/page.c`, `cdp_page.py`), URL schemes, script outside a page, `zebkit.ui`, Python, and CDP read back over HTTP. Headless and without the sandbox, as build machines need |
| `scripts/glibc-test.sh <profile>` | The C tests (libraries, services, PDF, the C API, `zebkit.*`, dialogs, popups, media capture, URL schemes) on glibc 2.17 and CentOS 7's libraries, every process of the engine included, without a container: CentOS 7 unpacked once into `out/blink/glibc-2.17/` |
| `cd bindings/rust && cargo test` | The Rust crates against the real engine |

## Measuring

| Script | What it writes |
|---|---|
| `scripts/measure.sh <profile>` | `docs/reports/<profile>.md`: the package's size, uncompressed and compressed, against Electron; the oldest glibc it runs on; what it expects from the system |
| `scripts/mapsize.py <profile>` | `docs/reports/<profile>-map.md`: the engine's bytes by the source directory they came from, from the linker map |
| `scripts/electron-baseline.sh` | `docs/reports/electron.md`: Electron's hello world, packaged and counted the same way |
| `scripts/bench.sh <profile> [before=<dir>]` | JavaScript and DOM workloads, best of three, against a saved package |
| `scripts/layout-bench.sh` | Text layout in zebkit and the pinned Electron: a chapter of a book in columns, laid out again as its width changes (`tests/bench/web/local/layout.html`) |
| `scripts/ui-bench.sh <profile> [rows]` | The same interface as `zebkit.ui` widgets and as a page: layout time, update time, memory |
| `scripts/web-bench.sh [--sites] [--check]` | What pages cost in zebkit and in the pinned Electron: CPU loading and at rest, memory, processes; `docs/reports/web-bench.md`. `--check` fails when zebkit goes over `tests/bench/web/limits.json` (`mise run bench:web`) |

Size counts uncompressed and as a download (`.tar.xz` at `xz -6`, `.zip` at
deflate level 9), both computed by `compressed_size` in `scripts/lib.sh`.

## With mise

| Task | What it does |
|---|---|
| `mise run r` | `scripts/release.sh`: the release packages with the tools, Linux in `dist/release`, macOS in `dist/release-macos` and Windows in `dist/release-windows` (cross-built, `docs/MACOS.md`, `docs/WINDOWS.md`), their archives `dist/zebkit-<version>-<target>.tar.xz`, and the archives' SHA-256 in `bindings/rust/zebkit-rs/engines.txt` |
| `mise run r:github` | The same, then the GitHub release `v<version>` with the archives (`gh`, logged in; the tree committed) |
| `mise run d` | `scripts/dist.sh debug`: the platform's development profile into `dist/debug`, with debug information |
| `mise example:linux:basic` | Builds and runs `examples/window.c` against `dist/release` (a URL after `--`) |
| `mise example:macos:basic` | Builds and runs the C embedding demo against the macOS framework |
| `mise example:ffmpeg` | Builds and runs `examples/ffmpeg.cpp` |
| `mise example:rust:window`, `example:rust:codecs` | The Rust crate's examples |

The examples add `--no-sandbox` where the system has no unprivileged
user namespaces for Chromium's sandbox. `mise d` works as a short form of
`mise run d`; `mise r` alone is mise's own short form of `mise run`, so the
release is `mise r r` or `mise run r`.

## Releases

A release is one archive per system, `x86_64-unknown-linux-gnu`,
`aarch64-apple-darwin` and `x86_64-pc-windows-msvc`, all built on Linux, whose SHA-256 goes
into `bindings/rust/zebkit-rs/engines.txt`, where the Rust crate checks what it
downloads; the crates and the engine share the version in `VERSION`. Build
(`mise run r`), commit `engines.txt`, then publish (`mise run r:github`).
Crates download only from a release anyone can read, so the repository
has to be public for that.

An archive, `zebkit-<version>-<target>.tar.xz`, unpacks to one directory
`zebkit-<version>-<target>/`: the package (the engine, its helper and data,
`include/`), and beside the engine the tools, built from that package by
`release.sh`:

| | Linux | macOS | Windows |
|---|---|---|---|
| the engine | `libzebkit.so.1`, `zebkit-helper`, data | `Zebkit.framework` (helper and data inside) | `zebkit.dll`, `zebkit.dll.lib`, `zebkit-helper.exe`, `zebkit_sandbox.lib`, data |
| the tools | `zebkit-run`, `zebkit-js`, `zebkit-mcp` | the same | the same, `.exe` |
| how a tool finds the engine | run path `$ORIGIN` | run path `@loader_path` (`@executable_path`) to the framework | beside it, as Windows finds DLLs |

The tools run from the unpacked directory as they are, and can be moved
only together with the engine. They are optimized and stripped;
`zebkit-mcp` is built `--release --locked`. On Linux they are linked against CentOS 7's glibc
2.17 (the root `scripts/glibc-test.sh --root` lays out), as Rust's std built
against a newer glibc asks for versions (`getrandom`, `GLIBC_2.25`) that
glibc 2.17's dynamic linker refuses even when weak; `release.sh` refuses a
tool that needs a newer glibc or names a path of the build machine. On
Windows they take part in Chromium's sandbox (`docs/WINDOWS.md`).
`release.sh` needs cargo, with Rust's `aarch64-apple-darwin` and
`x86_64-pc-windows-msvc` targets (`rustup target add`). The Rust crate's
`zebkit-build` leaves the tools out of what it copies beside an
application.

The tools add to an archive, unpacked / as `.tar.xz` (0.2.0's engine,
2026-11-07): Linux 1.1 / 0.4 MiB, macOS 0.9 / 0.35 MiB, Windows 4.8 / 1.0
MiB (the C tools carry the sandbox's 1.2 MiB each there).

### In a container

`docker/Dockerfile` is a machine for the whole release: Debian 13 with
what Chromium's tools call from the system, and mise. Its entry builds
both systems, runs `engine-test.sh` and `glibc-test.sh`, and publishes.

```sh
docker build -t zebkit-release --build-arg UID="$(id -u)" docker
run=(docker run --rm -it -v "$PWD:$PWD" -w "$PWD" -v zebkit-mise:/home/builder/.local/share/mise
     -v ~/MacOSX:/macos:ro)
"${run[@]}" zebkit-release --no-publish
git commit -am "<version>: ..."   # engines.txt has the new checksums
"${run[@]}" -e GH_TOKEN zebkit-release
```

The repository is mounted at the same path as outside, so the Chromium
tree, the build and the caches stay in it between runs and a second build
compiles only what changed; the `zebkit-mise` volume keeps mise's tools. `~/MacOSX` holds `MacOSX.sdk.tar.xz` and
`version.plist` from a Mac (`scripts/macos-toolchain.sh`), needed on the
first run only. The image is not a glibc 2.17 system and need not be:
the engine is compiled against Chromium's own sysroot, `package.sh`
refuses one that needs a newer glibc than 2.17, and `glibc-test.sh` runs
it on CentOS 7's before anything is published.
