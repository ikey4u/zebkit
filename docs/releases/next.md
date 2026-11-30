# zebkit 0.7.1 (draft)

**A draft.** Archive sizes are filled in by the release build.

This patch fixes a crash when an iOS app displays a PDF containing images
that PDFium downsamples. On iOS, Skia now uses its byte-limited image cache
when generating mipmaps. The standalone framework can render these pages
without a Chromium process to supply a discardable-memory allocator.

The original 313-page PDF was opened twice on an iPhone 15 Pro running
iOS 26.6.2. The first three pages rendered on each open, and manual
scrolling also completed without a crash.

| Archive | System | Unpacked | `.tar.xz` |
|---|---|---:|---:|
| **To fill at release** | | | |
