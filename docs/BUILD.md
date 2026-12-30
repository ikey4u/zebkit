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
  default targets are the engine and its helper; others, single object files
  included (`scripts/build.sh slim-windows obj/zebkit/engine/zebkit/window.obj`),
  are named after the profile. Never run `third_party/ninja/ninja` in an output
  directory siso builds: its `.ninja_deps` makes autoninja refuse, and what
  ninja rebuilt makes siso rebuild much of Chromium (build.sh removes a stray
  `.ninja_deps`). The compiler's occasional crashes under load are retried,
  up to eight runs while each fails on other files.
- **`package.sh <profile>`** assembles `out/blink/<profile>/package`: the
  library, the helper, ICU's data, V8's snapshots, the resource pack
  trimmed to what the engine uses (`scripts/trim-pak.py`), SwiftShader
  with its Vulkan loader, and `include/`, every binary stripped
  (`PACKAGE_STRIP=0` keeps the symbols).

Before redistributing a package, check that `LICENSE`, `NOTICE` and
`THIRD_PARTY_NOTICES.txt` are present and match the build. Keep them with
the binaries. See [Licensing](LICENSING.md) for the Apache-2.0 terms on
original zebkit code and the separate requirements for bundled libraries.

A package needs nothing on the target machine but what
`docs/reports/slim.md` lists: glibc 2.17 or newer and the libraries every
desktop has (X11, GLib, NSS, ALSA, D-Bus). `scripts/package.sh` refuses a
package that needs a newer glibc, and `scripts/glibc-test.sh` runs it on
CentOS 7's.

### Linux arm64

On x86-64 Linux, fetch the tree and install the target sysroot before
configuring the build. The package appears in
`out/blink/slim-linux-arm64/package`.

```sh
scripts/fetch-upstream.sh
cd upstream/chromium/src
python3 build/linux/sysroot_scripts/install-sysroot.py --arch=arm64
cd ../../..
profile=slim-linux-arm64
scripts/build.sh "$profile"
scripts/package.sh "$profile"
```

AArch64 uses ThinLTO without the x64 profile, CFI or relocation loader.
After a Chromium roll, install `llvm` and `pkg-config` and run
`FFMPEG_ONLY=linux/arm64 scripts/ffmpeg-config.sh` to refresh the checked-in
configuration and GN sources.

To check the package on the build host, use Debian 13's `qemu-user` and
`mmdebstrap`. Extract an arm64 runtime with the desktop libraries once.
Chromium's link sysroot alone cannot run the tests.

```sh
runtime="$PWD/.cache/debian13-arm64"
mmdebstrap --mode=chrootless --variant=extract --architectures=arm64 \
  --include=libc6,libgcc-s1,libdbus-1-3,libglib2.0-0t64,libnss3,libatk-bridge2.0-0t64,libxcomposite1,libxdamage1,libxfixes3,libxrandr2,libexpat1,libxkbcommon0,libgbm1,libudev1,libasound2t64 \
  trixie "$runtime" https://deb.debian.org/debian
scripts/linux-arm64-test.sh "$runtime/usr"
```

The script cross-compiles the C tests with Chromium's Clang
(`--target=aarch64-linux-gnu`), the same sysroot and the package's headers
and library. It runs vendor, services and PDF in strict mode, then transcodes
`tests/engine/pages/media/clip.webm` to H.264/AAC in MP4 with
`zebkit_ffmpeg`. The packaged FFmpeg must decode all 192 video frames and
produce audio with no decode errors. A populated arm64 root with
`lib/ld-linux-aarch64.so.1` also works in place of the extracted `usr` tree.

This checks the library without launching a browser. On Linux,
`scripts/engine-test.sh` uses the host compiler. The automated Linux archives
in `scripts/release.sh` and the CentOS 7 runtime in `scripts/glibc-test.sh`
remain x86-64 only. ARM64 release automation, glibc 2.17 runtime testing
and the full browser suite are separate work.

## macOS

On an Apple silicon Mac with full Xcode installed:

```sh
scripts/dist.sh release          # native engine and package into dist/release
scripts/example.sh macos-basic    # C embedding demo with Zebkit.framework
```

`slim-macos-native` uses the Mac's Xcode and disables the Linux-only ML
inliner and ThinLTO. `scripts/dist.sh debug` uses `slim-macos-native-dev`.

Release archives can still be cross-built on Linux, against Apple's SDK
from zsdk (`upstream.lock`, `scripts/zsdk.sh`). `docs/MACOS.md` has the steps:

```sh
scripts/macos-toolchain.sh                                    # once
scripts/build.sh slim-macos
scripts/package.sh slim-macos                                 # out/blink/slim-macos/package/Zebkit.framework
```

`scripts/engine-test.sh slim-macos` runs on the Mac, against the package
copied there.

iOS is built on Linux the same way, with the iPhone SDKs from zsdk
(`docs/MOBILE.md`):

```sh
scripts/release-ios.sh                                        # dist/release-ios
```

## Windows

Built on Linux, the same API: [docs/WINDOWS.md](WINDOWS.md).

## Profiles

| Profile | What it is |
|---|---|
| `slim` | The product: the engine as a library, without what an embedder does not need, optimized for speed where speed is spent (`docs/SIZE_AND_SPEED.md`) |
| `slim-linux-arm64` | Linux AArch64 shared library and helper built on x86-64 |
| `slim-macos` | `slim` for macOS on arm64; without PGO until Chromium's macOS profile is fetched |
| `slim-macos-native` | macOS on arm64 with installed Xcode, without ML inlining or ThinLTO |
| `slim-macos-native-dev` | The native macOS profile with debug information and DCHECKs |
| `slim-windows` | `slim` for Windows x64, built on Linux (`docs/WINDOWS.md`) |
| `slim-windows-sandbox` | `zebkit_sandbox.lib` for the application's executable on Windows, without link-time optimization |
| `slim-speed` | `slim` compiled for speed: `-O2` throughout, no size-trained inliner; 7 to 11% less CPU at layout and on animated pages, 30 MiB larger, 20 to 50 MB more memory a page (`docs/SIZE_AND_SPEED.md`) |
| `slim-dev` | `slim` with debug information and without the link-time optimization pass, for debuggers and profilers (`mise run d`) |
| `slim-chrome` | `slim` compiled as Google compiles Chrome, as far as a library allows; for measuring how much of the gap to Chrome's own build is how `slim` is compiled |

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
| `1xxx` | Chromium for zebkit: size and speed (relocations, optimization levels by directory, V8), the engine in the build, PDFium additions, content's and Blink's hooks for an embedder, FFmpeg's configuration |
| `0013` | macOS: what upstream does not build without Dawn |

A patch is named `NNNN-short-description.patch`
(`1085-serial-ports-without-a-platform-bluetooth.patch`), begins with what it
does and why, and what it saves if it is for size, and is listed in
`patches/series` (`patches/README.md`).

Every patch has to be carried to each Chromium release, so a build switch
in a profile is preferred to a patch wherever one exists.

## Testing

| Script | What it checks |
|---|---|
| `scripts/engine-test.sh <profile>` | What the engine exports; the libraries (`tests/engine/vendor.c`, `vendor.cc`), services, PDF, the C API, a page's `zebkit.*`, off-screen views and their frames in another process (`tests/engine/offscreen.c`, `examples/offscreen-host`; `ENGINE_TEST_SHOTS=<dir>` keeps their pictures), dialogs, printing to PDF and drag and drop from the C API and over CDP (`tests/engine/page.c`, `cdp_page.py`), URL schemes, script outside a page, `zebkit.ui`, Python, and CDP read back over HTTP. Headless and without the sandbox, as build machines need |
| `scripts/glibc-test.sh <profile>` | The C tests (libraries, services, PDF, the C API, `zebkit.*`, dialogs, popups, media capture, URL schemes) on glibc 2.17 and CentOS 7's libraries, every process of the engine included, without a container: CentOS 7 unpacked once into `out/blink/glibc-2.17/` |
| `cd bindings/rust && cargo test` | The Rust crates against the real engine |
| `bindings/golang`: `go run ./internal/check --headless` and the other checks in `internal/` | The Go binding against the real engine (`bindings/golang/README.md`); `engine-test.sh` builds and runs them, on macOS and Windows from the bundle |
| `scripts/check-bindings.py` | That Rust, Python, Go and host JavaScript each reach every function the headers export, and that each package's `LICENSE` is a copy of `LICENSE` |
| `scripts/check-surfaces.py` | That `src/engine/surfaces.json`, the registry of what the engine shows the person or asks of the system, matches the code (`docs/SYSTEM_INTEGRATION.md`) |
| `scripts/check.sh` (`mise run check`) | What a release is published after: the static checks, `engine-test.sh --fetch`, the suite in strict mode, `glibc-test.sh`, `web-bench.sh --check`; a pass is recorded for these sources in `out/blink/check/` (`--profile`, default `slim`) |
| `scripts/check.sh --static` (`mise run check:static`) | What needs no build: `bash -n` of the scripts, the Python files' syntax, `check-bindings.py`, `check-view-guards.py` (every `zebkit_view_*()` function checks its view and its thread), `check-reports.py` (below) |
| `scripts/check-reports.py` | That each report in `docs/reports` was measured on `upstream.lock`'s Chromium and Electron, and that the size and benchmark reports have their `Engine:` line; a report kept on purpose has a `> History:` line. `ZEBKIT_REPORTS_STALE_OK=1` makes a stale report a warning, for `--static` only |
| `scripts/sandbox-helper-test.sh <release .tar.xz>` | The Linux sandbox's set-user-ID helper installed from an archive and used (`docs/SANDBOX.md`). Without root it checks the archive's side and skips the rest; run as root on a test machine, a step of every release. The suite runs it as `sandbox-helper` |

`engine-test.sh` takes:

- `--only REGEX`: the tests whose names match, and only the programs they
  run built; one that matches no test fails at once.
- `--fetch`: what some tests take from the network, into `.cache`: the long
  real PDF, and the npm packages of the CDP clients (installed with
  `--ignore-scripts`: no browser), of the MCP client and Playwright's, at
  `upstream.lock`'s versions, and the crates of the Rust hosts in
  `examples/` (`cargo fetch --locked`). Then it exits; the run itself uses no
  network.
- `--strict`, or `ENGINE_TEST_STRICT=1`: a skip is a failure, of a whole
  test (no tool, no download) or of a part of one (a `skip <part>: <why>` or
  `narrowed: ...` line in its log, which the suite collects), and so is a
  test that exits 0 after printing `FAIL` lines. `ENGINE_TEST_EXPECTED_SKIPS`
  names skips it accepts: extended regular expressions, one a line, on the
  entries of the list the suite prints at the end, `<test>: <why>` or
  `<test>: <part>: <why>`.
- `--build-only DIR` and `--prebuilt DIR/programs`: the bundle for a machine
  with no compiler, and its run there (`docs/MACOS.md`, `docs/WINDOWS.md`).

A test passes only when it exits 0 and its log ends with `N of N checks
passed` (N above 0), the line `tests/engine/harness.py`, `harness.h` and
`script/helpers.mjs` print; the few that do not print it yet are named in
`engine-test.sh` (`no_result_line_yet`) and listed at the end of a run. The
features with one driver each run in each language the driver has a
program for: HTTP authentication, certificates and the user agent as
`<feature>-c`, `-python`, `-javascript` and `-rust` (and `user-agent-cdp`);
the console as `console-python`, `-javascript` and `-rust`, its C checks
being in `hooks`; popups as `popup-python` and `popup-rust`, C's being
`popup` (and `hooks`) and JavaScript's `window-open-javascript`; the hooks of `<zebkit/hooks.h>` run a group of modes in one engine,
`hook-<language>-<group>`. `cdp-clients` keeps Chrome's results in
`.cache/cdp-clients-results`, made again when Chrome, the clients or the test
change; a run in which Chrome failed a case is not kept.

`scripts/check.sh` runs the suite strict with its own list of expected
skips, what a Linux build machine (this one, the container below) cannot
avoid, written out in the script: the device choosers with no USB, HID or
serial device; `cdp-clients` and `network-stages`' comparison with no
Chrome; the native hosts' PDF tests while the hosts are not built
(`examples/native-host/README.md`); and parts only a Mac or Windows run has
with a person's screen (their clipboard, the Local Network grant, a
window's focus). Any other skip fails it. Its record,
`out/blink/check/passed-<key>`, holds the sources' key (`lib.sh`'s
`source_tree_key`), the profile, whether the run was strict and the tested
package's stamp (`out/blink/<profile>/package.stamp`); `release.sh
--publish` publishes only when all of them match: a strict pass, of `slim`,
of the package as it is now. `ZEBKIT_RELEASE_UNCHECKED=1` publishes without
and says so.

Heavy steps (builds, syncs, the release's cargo builds) run one at a time at
the lowest priority, under the lock `ZEBKIT_HEAVY_LOCK` (default
`.cache/heavy.lock`; point checkouts that share a machine at one file), and
on Linux wait while the load is above `ZEBKIT_HEAVY_MAX_LOAD` (30);
`ZEBKIT_JOBS` (12) is how many jobs they run.

## Measuring

| Script | What it writes |
|---|---|
| `scripts/measure.sh <profile>` | `docs/reports/<profile>.md`: the package's size, uncompressed and compressed, against Electron; the oldest glibc it runs on; what it expects from the system |
| `scripts/mapsize.py <profile>` | `docs/reports/<profile>-map.md`: the engine's bytes by the source directory they came from, from the linker map |
| `scripts/electron-baseline.sh` | `docs/reports/electron.md`: Electron's hello world, packaged and counted the same way |
| `scripts/bench.sh <profile> [before=<dir>]` | JavaScript and DOM workloads, best of three, against a saved package |
| `scripts/layout-bench.sh` | Text layout in zebkit and the pinned Electron: a chapter of a book in columns, laid out again as its width changes (`tests/bench/web/local/layout.html`) |
| `scripts/web-bench.sh [--sites] [--check]` | What pages cost in zebkit and in the pinned Electron: CPU loading and at rest, memory, processes; `docs/reports/web-bench.md`. `--check` fails when zebkit goes over `tests/bench/web/limits.json` (`mise run bench:web`) |

Size counts uncompressed and as a download (`.tar.xz` at `xz -6`, `.zip` at
deflate level 9), both computed by `compressed_size` in `scripts/lib.sh`.

## With mise

| Task | What it does |
|---|---|
| `mise run r` | `scripts/release.sh`: the release packages, Linux in `dist/release`, macOS in `dist/release-macos` and `dist/release-macos-intel` and Windows in `dist/release-windows` (cross-built, with the tools, `docs/MACOS.md`, `docs/WINDOWS.md`), Android in `dist/release-android` and iOS from `dist/release-ios` (made by `scripts/release-ios.sh`, `docs/MOBILE.md`), their archives `dist/zebkit-<version>-<target>.tar.xz`, and the archives' SHA-256 in `bindings/rust/zebkit-rs/engines.txt` |
| `mise run r:github:publish` | `scripts/release.sh --publish-only`: publishes what `mise run r` built into `dist/`, building nothing: the two tags, then what the release lacks is uploaded; what it has must be the same bytes (`gh`, logged in; the tree committed and pushed; `mise run check` passed, strict, on the same sources and package) |
| `mise run r:github` | `scripts/release.sh --publish`: `r` and `r:github:publish` in one run, for sources already built, measured, committed, checked and pushed (its build then does nothing); it checks for the pass before building |
| `mise run check` | `scripts/check.sh`: the checks a release needs (above); records the pass `r:github:publish` looks for |
| `mise run check:static` | `scripts/check.sh --static`: the checks that need no build |
| `mise run r:crate` | `scripts/publish-crates.sh`: the Rust crates at `VERSION` to crates.io (`CARGO_REGISTRY_TOKEN`; `--dry-run` to check only) |
| `mise run r:python` | `scripts/publish-python.sh`: the Python binding at `VERSION` to PyPI (`UV_PUBLISH_TOKEN` or `PYPI_TOKEN`; `--dry-run` to check only) |
| `mise run bench:web` | `scripts/web-bench.sh`: what web pages cost in zebkit against Electron; `--check` fails on a regression past `tests/bench/web/limits.json` |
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

A release is one archive per system: `x86_64-unknown-linux-gnu`,
`aarch64-apple-darwin`, `x86_64-apple-darwin`, `x86_64-pc-windows-msvc` and
`android` and `ios`, all built on Linux (`ios` by `scripts/release-ios.sh`
into `dist/release-ios` before the build, with the iPhone SDK copied from a
Mac, `docs/MOBILE.md`; or on a Mac and copied there;
`ZEBKIT_RELEASE_NO_IOS=1` releases without it); each one's SHA-256 goes
into `bindings/rust/zebkit-rs/engines.txt`, where the Rust crate checks what it
downloads; the crates and the engine share the version in `VERSION`.
`scripts/bump-version.sh X.Y.Z` gives the checkout a new version: `VERSION`,
every manifest and lock file of zebkit's crates, the Python package, the Go
binding's `BindingVersion`, README.md's instructions, and
`docs/releases/next.md` renamed to `docs/releases/<version>.md`; it commits
nothing. It drops the notes' "**A draft.**" paragraph and lists the parts
still marked **To fill at release**.

The version is compiled into the engine (`ZEBKIT_VERSION`, from `VERSION`),
so the build comes after the bump; the reports are measured on that build;
and the checks' record is of the sources as they are, reports and notes
included (`source_tree_key`; `engines.txt` is left out of it) and of the
package as its stamp is: so the checks come after the reports. The order:

1. **Bump.** `scripts/bump-version.sh X.Y.Z`, with the release's summary
   written in `docs/releases/next.md` (the paragraph after "**A draft.**",
   which the bump drops).
2. **Build.** `mise run r` (`scripts/release.sh`): `scripts/dist.sh
   release` builds the `slim` profile and packages it into
   `out/blink/slim/package`, the package `mise run check` tests, and copies
   it to `dist/release`; then macOS (Apple silicon and Intel), Windows and
   Android, and packs the iOS package `scripts/release-ios.sh` made; the archives in
   `dist/`, their SHA-256 in `bindings/rust/zebkit-rs/engines.txt`. It ends
   by naming the next steps.
3. **Measure, on that build.** The reports `scripts/check-reports.py` names
   as stale (`mise run check:static` lists them): `scripts/measure.sh slim`,
   `scripts/web-bench.sh`, `scripts/automation-bench.sh`, and on a Mac
   `tests/bench/equal/compare.py` for `electron-compare-macos.md`, or a
   `> History:` line on a report kept as it is. They write only
   `docs/reports/`; `measure.sh`'s `package.sh` finds the package up to
   date and leaves it. The parts of the release notes marked **To fill at
   release** are filled from this build and its runs: the archives' sizes,
   the suite's counts, and the runs on the test machines
   (`scripts/sandbox-helper-test.sh` on the Linux archive as root, the macOS
   and Windows bundles, `docs/MACOS.md`, `docs/WINDOWS.md`).
4. **Commit** `engines.txt`, the reports and the notes, and anything else
   the release has.
5. **Check.** `mise run check`: strict, on `out/blink/slim/package`,
   recorded for these sources. Nothing may change after it but
   `engines.txt`: a change of any other file, or a new package, means
   running it again.
6. **Push** the commit.
7. **Publish.** `mise run r:github:publish` (`scripts/release.sh
   --publish-only`), which builds nothing: it requires a clean tree, the
   checks' record for its sources and package, and HEAD on origin; it pushes
   two tags at the release's commit, `v<version>` and
   `bindings/golang/v<version>` (the Go module's), then creates the GitHub
   release with the archives, and checks that `go list -m` finds the module
   through the Go proxy.
8. **The crates**, `mise run r:crate`, then **the Python package**, `mise
   run r:python`; the crates download the release's archives, so they come
   after it.

`mise run r:github` is steps 2 and 7 in one run, for a tree that has been
through 2 to 6 already; on a new version its check for the pass, made
before building, stops it. `release.sh` reads and pushes the tags with git
at `origin`; where git cannot reach `origin` (the container below has no ssh
client, and `GH_TOKEN` authenticates only `gh`), at
`https://github.com/<owner>/<repository>` with `gh`'s credentials (`git -c
credential.helper='!gh auth git-credential'`).

A version whose tag `v<version>` exists, here or on origin, and whose
release has archives is published: `release.sh` stops before building and
asks for a new `VERSION`, and never rewrites that version's lines of
`engines.txt`; only `--publish-only` goes on, to upload archives the release
lacks with the bytes it names. An interrupted upload can leave a draft
release without a tag: the next run says so, and the draft is deleted (`gh
release delete v<version>`) before running again.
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

The tools add to an archive, unpacked / as `.tar.xz`, as last measured with
0.2.0's engine (Chromium 155) on 2026-11-07: Linux 1.1 / 0.4 MiB, macOS 0.9 / 0.35 MiB,
Windows 4.8 / 1.0 MiB (the C tools carry the sandbox's 1.2 MiB each there).

### In a container

`docker/Dockerfile` is a machine for the whole release: Debian 13 with
what Chromium's tools call from the system, what the tests drive the engine
with (Xvfb, labwc, a session bus, xdotool, `x11-utils`), Rust with the
macOS and Windows targets, and mise. Its entry, `docker/publish.sh`:

1. sets up the macOS and Windows toolchains once, when `.cache/sdk` (or
   `ZEBKIT_SDK_DIR`) has neither: `scripts/fetch-upstream.sh`,
   `scripts/macos-toolchain.sh` and `scripts/windows-toolchain.sh`, which
   check out Apple's and Microsoft's SDKs from zsdk (`upstream.lock`) into
   `.cache/zsdk` and fetch what Chromium's DEPS pins beside them;
2. runs `mise run r` (all three systems built and packed, their checksums
   written into `engines.txt`); while `docs/reports` has reports measured
   before (`check-reports.py`), it stops there: measure them on this build
   (step 3 above), commit them with `engines.txt` and the notes, push, and
   run it again; then `mise run check` (`scripts/check.sh`, strict);
3. with `--no-publish`, stops there. Otherwise it stops too while the tree has
   changes (`engines.txt` with new checksums): commit and push them and
   run it again;
4. a run on a clean tree whose `dist/` archives are those `engines.txt` names
   and whose sources have a strict pass of the checks recorded builds
   nothing: it runs `scripts/release.sh --publish-only` (`GH_TOKEN` needed).
   When the sources changed after the build, it builds and checks again
   instead.

```sh
docker build -t zebkit-release --build-arg UID="$(id -u)" docker
run=(docker run --rm -it -v "$PWD:$PWD" -w "$PWD" -v zebkit-mise:/home/builder/.local/share/mise)
"${run[@]}" -e GH_TOKEN zebkit-release   # build, check; stops for the commit
git commit -am "<version>: ..." && git push   # engines.txt has the new checksums
"${run[@]}" -e GH_TOKEN zebkit-release   # publishes what was built and checked
```

The repository is mounted at the same path as outside, so the Chromium
tree, the build and the caches stay in it between runs and a second build
compiles only what changed; the `zebkit-mise` volume keeps mise's tools. The image is not a glibc 2.17 system and need not be:
the engine is compiled against Chromium's own sysroot, `package.sh`
refuses one that needs a newer glibc than 2.17, and `glibc-test.sh` runs
it on CentOS 7's before anything is published.
