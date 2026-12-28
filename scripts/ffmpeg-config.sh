#!/usr/bin/env bash
# Generate zebkit's configuration of FFmpeg into src/ffmpeg, which the
# engine builds with (zebkit_ffmpeg = true, patches/1017).
#
#   scripts/ffmpeg-config.sh [--no-build]
#
# --no-build takes FFmpeg's builds already in the tree, from a run before;
# FFMPEG_ONLY=<os> or <os>/<arch> (mac/x64) builds that system's and takes the
# others from a run before. FFMPEG_ONLY=linux/arm64 generates the separate
# Linux arm64 configuration, without the other systems' builds.
#
# Chromium's FFmpeg has what a browser plays. Applications need more of it
# (audio resampled for Whisper, frames scaled, files remuxed, VP8 and
# VP9 frames), so zebkit's adds, to Chrome's configuration:
#
#   libswresample and libswscale, the file protocol, the MP4, MOV, Matroska
#   and WebM muxers, and VP8 and VP9 decoding through the engine's libvpx
#   (FFmpeg's wrapper is 1.1 MiB smaller than its own VP9 decoder)
#
#   encoding, for applications that record or stream: AAC by FFmpeg's own
#   encoder, H.264 by the engine's OpenH264 (BSD; x264 would make the engine
#   GPL) through FFmpeg's wrapper; FLV in and out; and the network for live
#   streams: RTMP, RTMPT and, over TLS on the engine's BoringSSL, RTMPS and
#   RTMPTS; RTSP and RTSPS in and out over RTP, UDP and TCP (patches/1090)
#
# The work is Chromium's own tools for FFmpeg (media/ffmpeg/scripts): FFmpeg's
# configure and make for each platform zebkit builds (Linux x86-64, macOS
# arm64 and x86-64, and Windows x64 from Linux), then generate_gn.py, which finds the sources of the
# objects built. That writes into the FFmpeg tree it reads, so it runs on a
# copy. Run again when Chromium's FFmpeg changes (a new CHROMIUM_VERSION).
#
# Windows needs the Windows SDK (scripts/windows-toolchain.sh). Without it
# Windows is not built: FFmpeg's Windows build from a run before is taken if
# the tree has one; if not, only the other systems' configurations are
# written, and the source list, which needs every system, stays as it is.

source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

FLAGS=(
    --disable-unstable
    --enable-swresample
    --enable-swscale
    --enable-protocol=file
    --enable-muxer=mp4,mov,matroska,webm,ipod
    --enable-libvpx
    --enable-decoder=libvpx_vp8,libvpx_vp9
    "--extra-cflags=-I$SRC_DIR/third_party/libvpx/source/libvpx"
    # Encoding and live streams.
    --enable-encoder=aac,libopenh264
    --enable-libopenh264
    --enable-muxer=flv,rtsp,rtp,adts
    --enable-demuxer=flv,live_flv,rtsp,sdp,rtp
    --enable-bsf=h264_mp4toannexb,aac_adtstoasc,extract_extradata
    --enable-network
    --enable-openssl
    --enable-protocol=tcp,udp,rtp,tls,rtmp,rtmps,rtmpt,rtmpts
    "--extra-cflags=-I$SRC_DIR/third_party/openh264/src/codec/api"
    "--extra-cflags=-I$SRC_DIR/third_party/boringssl/src/include"
)
PLATFORMS=("linux x64" "mac arm64" "mac x64" "win x64")
linux_arm64=0
gni_name=ffmpeg_generated.gni
if [[ "${FFMPEG_ONLY:-}" == linux/arm64 ]]; then
    linux_arm64=1
    PLATFORMS=("linux arm64")
    gni_name=ffmpeg_linux_arm64.gni
    # generate_gn.py runs in a copy outside the Chromium checkout, where
    # depot_tools cannot locate the checkout's gn for formatting.
    export PATH="$SRC_DIR/buildtools/linux64:$PATH"
fi

ffmpeg="$SRC_DIR/third_party/ffmpeg"
scripts="$SRC_DIR/media/ffmpeg/scripts"
out="$ZEBKIT_ROOT/src/ffmpeg"
work="$CACHE_DIR/ffmpeg-gen"
[[ -d "$ffmpeg" ]] || die "no upstream tree; run scripts/fetch-upstream.sh first"
export PATH="$SRC_DIR/third_party/llvm-build/Release+Asserts/bin:$PATH"

# Whether FFmpeg can be built for Windows here, and whether a run before did.
windows_sdk=0
[[ -f "$SDK_DIR/windows/win_toolchain.json" ]] && windows_sdk=1
windows_built=0
[[ -d "$ffmpeg/build.x64.win/Chrome" ]] && windows_built=1
if (( ! linux_arm64 && ! windows_sdk )); then
    [[ "${FFMPEG_ONLY:-}" == win ]] && die "FFMPEG_ONLY=win needs the Windows SDK; run scripts/windows-toolchain.sh first"
    if (( windows_built )); then
        log "no Windows SDK: skipping FFmpeg's build for Windows, taking the one of a run before (scripts/windows-toolchain.sh sets the SDK up)"
    else
        log "no Windows SDK and no build of a run before: skipping Windows; src/ffmpeg/ffmpeg_generated.gni and its renamed files stay as they are, only the other systems' configurations are written (scripts/windows-toolchain.sh sets the SDK up)"
        PLATFORMS=("linux x64" "mac arm64" "mac x64")
    fi
fi

# configure checks that libvpx, OpenH264 and OpenSSL link, which the engine's
# libvpx, OpenH264 and BoringSSL do in the end: a library with the entry
# points it looks for does for each check, and for OpenH264, which configure
# finds with pkg-config only, a pkg-config file. BoringSSL lacks the one
# function configure checks OpenSSL with (DTLS_get_data_mtu, of DTLS, which
# zebkit does not build): a header of the stand-ins' declares it for the check,
# and patches/1090 gives FFmpeg's TLS what BoringSSL does not have. The
# header comes before BoringSSL's, which it includes next.
stub_libs() {
    local os="$1" arch="$2" dir="$CACHE_DIR/ffmpeg-vpx-stub/$1"
    # The systems' first processors keep the name they had (it is in each
    # configuration's comment); macOS on Intel has one of its own.
    [[ "$os" == mac && "$arch" == x64 ]] && dir="$CACHE_DIR/ffmpeg-vpx-stub/mac-x64"
    local target=x86_64-unknown-linux-gnu
    if [[ "$os" == linux && "$arch" == arm64 ]]; then
        dir="$CACHE_DIR/ffmpeg-vpx-stub/linux-arm64"
        target=aarch64-unknown-linux-gnu
    fi
    [[ "$os" == mac && "$arch" == arm64 ]] && target=arm64-apple-macos13
    [[ "$os" == mac && "$arch" == x64 ]] && target=x86_64-apple-macos13
    [[ "$os" == win ]] && target=x86_64-pc-windows-msvc
    mkdir -p "$dir/include/openssl" "$dir/pkgconfig"
    printf 'void *vpx_codec_vp8_dx(void) { return 0; }\nvoid *vpx_codec_vp9_dx(void) { return 0; }\n' > "$dir/vpx.c"
    printf 'void WelsGetCodecVersion(void) {}\n' > "$dir/openh264.c"
    printf 'unsigned long DTLS_get_data_mtu(const void *ssl) { return 0; }\n' > "$dir/ssl.c"
    printf 'void OPENSSL_init_crypto(void) {}\n' > "$dir/crypto.c"
    printf '#include_next <openssl/ssl.h>\n#ifdef OPENSSL_IS_BORINGSSL\nsize_t DTLS_get_data_mtu(const SSL *ssl);\n#endif\n' \
        > "$dir/include/openssl/ssl.h"
    # No Cflags: the headers are in FLAGS, and configure hands a pkg-config
    # file's Cflags to the linker too, which macOS's ld64.lld refuses.
    printf 'Name: openh264\nDescription: the engine'"'"'s OpenH264\nVersion: 2.6.0\nCflags:\nLibs: -L%s -lopenh264\n' \
        "$dir" > "$dir/pkgconfig/openh264.pc"
    local name
    for name in vpx openh264 ssl crypto; do
        clang --target="$target" -c "$dir/$name.c" -o "$dir/$name.o"
        rm -f "$dir/lib$name.a" "$dir/$name.lib"
        llvm-ar rcs "$dir/lib$name.a" "$dir/$name.o"
        # MSVC's naming, for link.exe's -l<name>.
        [[ "$os" == win ]] && cp "$dir/lib$name.a" "$dir/$name.lib"
    done
    echo "$dir"
}

build=1
[[ "${1:-}" == --no-build ]] && build=0
for platform in "${PLATFORMS[@]}"; do
    (( build )) || break
    [[ -n "${FFMPEG_ONLY:-}" && "${platform%% *}" != "$FFMPEG_ONLY" && "${platform/ //}" != "$FFMPEG_ONLY" ]] && continue
    [[ "${platform%% *}" == win ]] && (( ! windows_sdk )) && continue
    [[ "${platform%% *}" != mac || -d "$SRC_DIR/build/mac_files/xcode_binaries" ]] \
        || die "no macOS SDK to build FFmpeg for macOS; run scripts/macos-toolchain.sh first, or FFMPEG_ONLY=linux"
    log "configuring and building FFmpeg for $platform"
    # shellcheck disable=SC2086
    stub="$(stub_libs $platform)"
    libpath="-L$stub"
    [[ "${platform%% *}" == win ]] && libpath="/LIBPATH:$stub"
    tools=()
    if (( linux_arm64 )); then
        tools=(--ar=llvm-ar --nm=llvm-nm --ranlib=llvm-ranlib --strip=llvm-strip --pkg-config=pkg-config)
    fi
    # shellcheck disable=SC2086
    (cd "$ffmpeg" && PKG_CONFIG_PATH="$stub/pkgconfig" PKG_CONFIG_LIBDIR="$stub/pkgconfig" \
        python3 "$scripts/build_ffmpeg.py" $platform --branding Chrome -- \
        "--extra-cflags=-I$stub/include" "${FLAGS[@]}" "--extra-ldflags=$libpath" "${tools[@]}")
done

# The shared source list needs every desktop build. The Linux arm64 list is
# generated from its own build.
regenerate=1
(( linux_arm64 || windows_sdk || windows_built )) || regenerate=0
if (( linux_arm64 )); then
    [[ -f "$ffmpeg/build.arm64.linux/Chrome/THIS_BUILD_WORKED" ]] \
        || die "no Linux arm64 FFmpeg build to generate from"
fi
log "finding the sources of what was built"
# The copy is laid out as in Chromium's tree, src/third_party/ffmpeg, beside
# the license checker the script runs.
copy="$work/src/third_party/ffmpeg"
rm -rf "$work"
mkdir -p "$work/builds" "$copy"
(cd "$ffmpeg" && tar --exclude='./build.*' --exclude=./.git -cf - .) | tar -xf - -C "$copy"
ln -s "$SRC_DIR/third_party/devscripts" "$work/src/third_party/devscripts"
# The files it renames include their originals as
# "../../third_party/ffmpeg/...", which it then reads: from two directories
# down too.
ln -s .. "$copy/third_party/ffmpeg" 2>/dev/null || { mkdir -p "$copy/third_party"; ln -s .. "$copy/third_party/ffmpeg"; }
for platform in "${PLATFORMS[@]}"; do
    read -r os arch <<< "$platform"
    ln -s "$ffmpeg/build.$arch.$os" "$work/builds/build.$arch.$os"
done
# It writes the files it renames relative to where it runs: in the copy.
# Chromium's generate_gn.py, with two changes for zebkit's components. udp.c,
# of the network for RTSP, includes Apple's "TargetConditionals.h" in quotes,
# which the script follows as one of FFmpeg's files and does not find: a
# system header, in the list it skips for not being there. And some of what
# it leaves out for size is called now (KEEP).
(( regenerate )) && (cd "$copy" && python3 -W ignore - -s "$copy" -b "$work/builds" <<PY)
import sys
sys.path.insert(0, "$scripts")
sys.argv[0] = "$scripts/generate_gn.py"
import os
import generate_gn
generate_gn.IGNORED_INCLUDE_FILES += ["TargetConditionals.h", "udplite.h"]
# Objects the script leaves out for size which zebkit's FFmpeg calls: SDP for
# RTSP, HMAC (with the SHA-512 it offers), DES and RC4 for RTMP's and RTSP's
# handshakes and sign-ins, least
# squares for the AAC encoder, and the audio FIFO, which the media tools and
# applications (<zebkit/vendor/ffmpeg.h>) frame audio for encoders with.
KEEP = {"libavformat/sdp.o", "libavutil/hmac.o", "libavutil/sha512.o", "libavutil/des.o",
        "libavutil/rc4.o", "libavutil/lls.o", "libavutil/audio_fifo.o"}
clean = generate_gn.CleanObjectFiles
def keep_what_zebkit_calls(object_files):
    before = list(object_files)
    clean(object_files)
    for name in before:
        if name.replace(os.sep, "/") in KEEP and name not in object_files:
            object_files.append(name)
    return object_files
generate_gn.CleanObjectFiles = keep_what_zebkit_calls
generate_gn.main()
PY

# Into a copy, and over $out by content: a file that did not change keeps its
# time, and a build going on elsewhere does not see it change.
final="$out"
out="$work/out"
log "writing $final"
mkdir -p "$out"
cp -a "$final/$gni_name" "$out/" 2>/dev/null || true
for platform in "${PLATFORMS[@]}"; do
    read -r os arch <<< "$platform"
    # What copy_config.sh copies for Chromium's configurations.
    from="$ffmpeg/build.$arch.$os/Chrome"
    to="$out/config/$os/$arch"
    mkdir -p "$to"
    for file in config.h config.asm config_components.h config_components.asm \
                libavutil/avconfig.h libavutil/ffversion.h libavcodec/bsf_list.c \
                libavcodec/codec_list.c libavcodec/parser_list.c libavformat/demuxer_list.c \
                libavformat/muxer_list.c libavformat/protocol_list.c; do
        [[ -f "$from/$file" ]] || continue
        mkdir -p "$to/$(dirname "$file")"
        # The configure line names the checkout, and the Windows SDK's place on
        # this machine; neither belongs in the repository.
        sed -E -e "s|$ZEBKIT_ROOT/||g" -e "s#(/winsysroot:?)[^ ']*#\1#g" "$from/$file" > "$to/$file"
        if (( linux_arm64 )); then
            sed -i -E 's/[[:blank:]]+$//' "$to/$file"
        fi
    done
done
if (( regenerate )); then
cp "$copy/ffmpeg_generated.gni" "$out/$gni_name"
# Files generate_gn.py made for sources whose objects would share a name.
(cd "$copy" && find . -name 'autorename_*' -newer "$work/builds" -type f) | while read -r file; do
    mkdir -p "$out/autorename/$(dirname "$file")"
    cp "$copy/$file" "$out/autorename/$file"
done
# The list names them as FFmpeg's own; they are zebkit's.
python3 -I - "$out" "$gni_name" <<'PY'
import pathlib, sys
out = pathlib.Path(sys.argv[1])
gni = out / sys.argv[2]
text = gni.read_text()
for path in sorted((out / "autorename").rglob("autorename_*")):
    relative = path.relative_to(out / "autorename").as_posix()
    text = text.replace(f'"{relative}"', f'"//zebkit/ffmpeg/autorename/{relative}"')
# Imported from //zebkit/ffmpeg, where FFmpeg's options are not.
text = text.replace('import("ffmpeg_options.gni")', 'import("//third_party/ffmpeg/ffmpeg_options.gni")')
# generate_gn.py leaves out sdp.c for size, which nothing of Chromium's
# FFmpeg calls; the MOV and MP4 muxers do (its stubs, without RTP).
# With RTSP, which needs it whole, the script has it already.
if '"libavformat/sdp.c"' not in text:
    text += """
# zebkit: sdp.c, which the MOV and MP4 muxers call; Chromium's script leaves
# it out (scripts/ffmpeg-config.sh).
ffmpeg_c_sources += [ "libavformat/sdp.c" ]
"""
gni.write_text(text)
PY
if (( linux_arm64 )); then
    gn format "$out/$gni_name"
fi
else
    # The list as it is.
    rm -f "$out/$gni_name"
fi
python3 -I - "$out" "$final" "$regenerate" "$gni_name" <<'PY'
import pathlib, shutil, sys
new, old = map(pathlib.Path, sys.argv[1:3])
names = {p.relative_to(new) for p in new.rglob("*") if p.is_file()}
# The desktop and Linux arm64 lists share renamed sources. Keep any
# wrapper still referenced by a list we did not regenerate.
if sys.argv[3] == "1":
    other = [p.read_text() for p in old.glob("ffmpeg_*.gni") if p.name != sys.argv[4]]
    for path in sorted((old / "autorename").rglob("*")):
        name = path.relative_to(old)
        if path.is_file() and name not in names and not any(f'"//zebkit/ffmpeg/{name}"' in gni for gni in other):
            print("removing", name)
            path.unlink()
# A renamed file's first line is the time it was generated.
def text(path):
    return path.read_bytes().split(b"\n", 1)[-1] if "autorename_" in path.name else path.read_bytes()
for name in names:
    target = old / name
    if not target.exists() or text(new / name) != text(target):
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(new / name, target)
PY
log "done: $final"
