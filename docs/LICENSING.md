# Licensing

What zebkit is under, what it contains, and what an application that ships
it has to do. This is a summary for developers, not legal advice; the
licenses themselves are what count.

## zebkit

Original zebkit code in this revision, including the embedder, bindings,
tools and build scripts, is licensed under the Apache License, Version 2.0
(`Apache-2.0`). See [LICENSE](../LICENSE). Earlier versions distributed
under LGPL-2.1-or-later remain available under those terms.

### Which license applies to my build?

Check the source revision and the package separately. For example,
[0.8.1](https://github.com/ikey4u/zebkit/tree/v0.8.1) shipped under
LGPL-2.1-or-later. A checkout of `main` can still carry that version number
until the next release. If you build a binding from source and download a
prebuilt engine, keep the license and notices from that engine archive.

Third-party sources, upstream portions of patches, generated material
derived from upstream sources and bundled dependencies retain their
respective licenses. This includes the Playwright code in
`src/engine/playwright`. See the applicable files and release notices.

## What the engine contains

The engine is Chromium (the version in `upstream.lock`) with the patches in
`patches/`, built by the profiles in `profiles/`. It contains the libraries
Chromium uses, each under its own license: BSD-style for most of Chromium,
V8 and Skia; the GNU Library General Public License, version 2 or later, for
Blink's code that came from WebKit and KDE; LGPL 2.1 or later
for FFmpeg; BSD-style, MIT or similar permissive licenses for PDFium,
ICU, HarfBuzz, FreeType, zlib, Zstandard, Brotli, libjpeg-turbo, libwebp,
libvpx, dav1d, Opus, BoringSSL (OpenSSL and ISC) and others; SQLite is in
the public domain.

From the release after 0.4.0 on, every release archive has three files at
its top:

| File | What it is |
|---|---|
| `LICENSE` | zebkit's license for that release |
| `NOTICE` | what the archive is, its license, and where its exact source is: the repository at the tag `v<version>` |
| `THIRD_PARTY_NOTICES.txt` | every third-party component in the engine with its license text, then the Rust crates compiled into `zebkit-mcp` |

`THIRD_PARTY_NOTICES.txt` is made at packaging time by
`scripts/third-party-notices.py`: for the engine, Chromium's own tool
(`tools/licenses/licenses.py`, what Chrome's `about:credits` page comes
from) over the GN dependencies of `//zebkit/engine:engine` for that
system, so that it lists what is linked and nothing else; for
`zebkit-mcp`, the crates `cargo metadata` resolves for the target, normal
dependencies only. Each system's archive has its own list.

**FFmpeg** is configured with its LGPL parts only: `CONFIG_GPL`,
`CONFIG_GPLV3` and `CONFIG_NONFREE` are 0 in every configuration
(`src/ffmpeg/config`).

## Shipping zebkit with an application

Open and closed source applications can use zebkit. When redistributing
Apache-licensed code, include the license, mark modified files, preserve
applicable notices in source distributions and carry forward relevant
NOTICE attributions as required by section 4. Apache-2.0 does not require
publishing your changes to zebkit's own code.

For the engine binaries, also distribute `NOTICE` and
`THIRD_PARTY_NOTICES.txt`. Check the terms for each included dependency.
For LGPL components, provide the corresponding source including changes
using a method permitted by the applicable license. Keep the shared engine
replaceable and allow reverse engineering for debugging modifications.
If libraries are linked statically, assess whether you must also provide
object files or other material needed to relink. The release tag identifies
the upstream revision and build instructions. Retain the exact sources
used for your build.

## Codecs

The engine decodes H.264 and AAC, as Chrome and Electron do
(`proprietary_codecs = true`, `ffmpeg_branding = "Chrome"`), besides VP8,
VP9, AV1, Opus and others. These codecs are covered by patents in some
countries; their licensing, where it applies, is the distributor's to
consider. zebkit adds no license for them.

## Signing on macOS and Windows

Not a licensing matter, but part of shipping: on macOS the engine's helper,
`Zebkit.framework/Versions/A/Helpers/Zebkit Helper.app`, is signed and
notarized with the application, as Chrome's and CEF's helpers are. The
release archives are signed ad hoc only; signing with a Developer ID and
notarization are the application's (`docs/MACOS.md`).
