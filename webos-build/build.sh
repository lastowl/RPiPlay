#!/bin/bash
set -e

# Cross-compile RPiPlay for LG webOS 2.x (ARM soft-float, glibc 2.19)
# Run from the RPiPlay root directory: ./webos-build/build.sh
# Optional ALAC: first run webos-build/buffered_alac_build.sh and then
# RPIPLAY_WITH_ALAC=1 ./webos-build/build.sh
# For the music test TV only, also set RPIPLAY_MUSIC_TEST=1 to enable
# the music backend at startup without editing the installed supervisor.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_IMAGE="rpiplay-webos-builder"
OUTPUT_DIR="$SCRIPT_DIR/output"

echo "=== Building RPiPlay for webOS ==="
echo "Root: $ROOT_DIR"

# Lab packages share the FDK cache, but have their own binary directory.
BINARY_DIR="$OUTPUT_DIR"
if [ "${RPIPLAY_PACKAGE_INTEGRATED:-0}" = 1 ]; then
    BINARY_DIR="$OUTPUT_DIR/integrated"
    RPIPLAY_WITH_ALAC=1
    RPIPLAY_MUSIC_TEST=1
    RPIPLAY_MUSIC_VERSION_TEST=1
fi
if [ "${RPIPLAY_SMP_LIVE:-0}" = 1 ]; then BINARY_DIR="$OUTPUT_DIR/native-live"; fi
mkdir -p "$BINARY_DIR"

if [ "${RPIPLAY_CACHED_BUILDER:-0}" != 1 ]; then
    echo "=== Building Docker cross-compilation environment ==="
    docker build -t "$BUILD_IMAGE" "$SCRIPT_DIR"
fi

# Run the build inside Docker
# Mount tv-sysroot so we can link against the TV's actual glibc 2.19
docker run --rm --network none --pull never \
    -e "RPIPLAY_PACKAGE_INTEGRATED=${RPIPLAY_PACKAGE_INTEGRATED:-0}" \
    -e "RPIPLAY_SMP_LIVE=${RPIPLAY_SMP_LIVE:-0}" \
    -e "RPIPLAY_MUSIC_VERSION_TEST=${RPIPLAY_MUSIC_VERSION_TEST:-0}" \
    -e "RPIPLAY_MUSIC_TEST=${RPIPLAY_MUSIC_TEST:-0}" \
    -e "RPIPLAY_WITH_ALAC=${RPIPLAY_WITH_ALAC:-0}" \
    -v "$ROOT_DIR:/src:ro" \
    -v "$SCRIPT_DIR:/webos:ro" \
    -v "$OUTPUT_DIR:/output" \
    -v "$BINARY_DIR:/bin-out" \
    "$BUILD_IMAGE" \
    bash -c '
set -e

CC=arm-webos-linux-gnueabi-gcc
CXX=arm-webos-linux-gnueabi-g++
# webosbrew SDK (buildroot-nc4 2026.08-webos): glibc 2.12, soft-float - the
# toolchain is built soft-float-only and forces it (verified: no
# Tag_ABI_VFP_args in the output ELF), same ABI as the previous builds.
# A future softfp-only SDK would then fail loudly at link, not silently.
CFLAGS="-O2 -march=armv7-a -mfpu=neon-fp16 -mfloat-abi=soft -fno-stack-protector"
CXXFLAGS="$CFLAGS"

OPENSSL_DIR=/deps/openssl-arm
PLIST_DIR=/deps/libplist-arm

# Isolated GStreamer/glib headers (ARM32 glibconfig.h)
GST_CFLAGS="-I/deps/gst-cross-include/gstreamer-1.0 -I/deps/gst-cross-include/glib-2.0 -I/deps/gst-cross-include/glib-config"

echo "=== Compiling RPiPlay ==="

WORKDIR=/tmp/rpiplay-build
mkdir -p $WORKDIR/obj

# Include paths
INC="-I/src/lib -I/src/lib/playfair -I/src/lib/llhttp -I/src/renderers"
INC="$INC -I$OPENSSL_DIR/include -I$PLIST_DIR/include"
INC="$INC $GST_CFLAGS"

# Defines — no _FILE_OFFSET_BITS=64 / _LARGEFILE64_SOURCE: they redirect to
# 64-bit symbols that the SDK glibc 2.12 does not have
DEFS="-DSTANDALONE -D__STDC_CONSTANT_MACROS -D__STDC_LIMIT_MACROS"
DEFS="$DEFS -DTARGET_POSIX -D_LINUX -D_REENTRANT"
DEFS="$DEFS -DRPIPLAY_OMX_AUDIO -DRPIPLAY_WEBOS -DHAS_GSTREAMER_RENDERER -DHAS_DUMMY_RENDERER"
DEFS="$DEFS -DOPENSSL_API_COMPAT=0x10101000L"
if [ "$RPIPLAY_PACKAGE_INTEGRATED" = 1 ]; then
    DEFS="$DEFS -DRPIPLAY_INTEGRATED -DRPIPLAY_DACP -DRPIPLAY_CLASSIC"
fi

ALAC_LIBS=""
if [ "$RPIPLAY_WITH_ALAC" = 1 ]; then
    ALAC_DIR=/webos/output/alac
    for path in include/libavcodec/avcodec.h lib/libavcodec.a lib/libavutil.a; do
        if [ ! -f "$ALAC_DIR/$path" ]; then
            echo "Missing $ALAC_DIR/$path. Run webos-build/buffered_alac_build.sh first." >&2
            exit 1
        fi
    done
    DEFS="$DEFS -DRPIPLAY_WITH_ALAC"
    if [ "$RPIPLAY_MUSIC_TEST" = 1 ]; then
        DEFS="$DEFS -DRPIPLAY_MUSIC_TEST"
        if [ "$RPIPLAY_MUSIC_VERSION_TEST" = 1 ]; then
            DEFS="$DEFS -DRPIPLAY_MUSIC_VERSION_DEFAULT"
        fi
    fi
    # Link libatomic statically so the TV needs no extra system library.
    ALAC_LIBS="$ALAC_DIR/lib/libavcodec.a $ALAC_DIR/lib/libavutil.a -Wl,-Bstatic -latomic -Wl,-Bdynamic"
fi

# Compile playfair
echo "  playfair..."
for f in /src/lib/playfair/*.c; do
    $CC $CFLAGS $DEFS $INC -c "$f" -o "$WORKDIR/obj/$(basename ${f%.c}).o"
done

# Compile llhttp
echo "  llhttp..."
for f in /src/lib/llhttp/*.c; do
    $CC $CFLAGS $DEFS $INC -c "$f" -o "$WORKDIR/obj/$(basename ${f%.c}).o"
done

# Compile airplay lib (skip dnssd.c — replaced by our mDNS)
echo "  airplay lib..."
for f in /src/lib/*.c; do
    if [ "$(basename $f)" = "dnssd.c" ]; then
        echo "    skipping dnssd.c (replaced by webos mDNS)"
        continue
    fi
    $CC $CFLAGS $DEFS $INC -c "$f" -o "$WORKDIR/obj/$(basename ${f%.c}).o"
done

# Compile custom mDNS
echo "  webos mDNS..."
$CC $CFLAGS $DEFS $INC -c /webos/dnssd_mdns.c -o $WORKDIR/obj/dnssd_mdns.o

# Compile renderers
echo "  renderers..."
$CC $CFLAGS $DEFS $INC -c /src/renderers/video_renderer_dummy.c -o $WORKDIR/obj/video_renderer_dummy.o
$CC $CFLAGS $DEFS $INC -c /src/renderers/audio_renderer_dummy.c -o $WORKDIR/obj/audio_renderer_dummy.o

# fdk-aac (AAC-ELD decode + AAC-LC encode for the audio renderer).
# Sources never change, so objects are cached in the output dir.
FDK=/src/renderers/fdk-aac
FDK_INC=""
for d in $FDK/lib*/include; do FDK_INC="$FDK_INC -I$d"; done
FDK_CACHE=/output/.fdk-obj-softfp   # ABI-tagged: old float-abi=soft objects must not be reused
if [ ! -f $FDK_CACHE/.done ]; then
    echo "  fdk-aac (first build, cached afterwards)..."
    mkdir -p $FDK_CACHE
    n=0
    for f in $FDK/lib*/src/*.cpp; do
        o=$FDK_CACHE/fdk_$(basename $(dirname $(dirname $f)))_$(basename ${f%.cpp}).o
        $CXX $CXXFLAGS -fno-exceptions -fno-rtti $FDK_INC -c "$f" -o "$o" &
        n=$((n+1))
        [ $((n % 8)) -eq 0 ] && wait
    done
    wait
    touch $FDK_CACHE/.done
fi
cp $FDK_CACHE/*.o $WORKDIR/obj/

echo "  webos renderers..."
binary=/bin-out/rpiplay
if [ "$RPIPLAY_SMP_LIVE" = 1 ]; then
    DEFS="$DEFS -DRPIPLAY_SMP_LIVE"
    $CC $CFLAGS $DEFS $INC -I/webos -c /webos/smp_live.c -o $WORKDIR/obj/smp_live.o
fi
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/mirror_profile.c -o $WORKDIR/obj/mirror_profile.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/video_renderer_webos.c -o $WORKDIR/obj/video_renderer_webos.o
$CC $CFLAGS $DEFS $INC -I/webos $FDK_INC -c /webos/audio_renderer_webos.c -o $WORKDIR/obj/audio_renderer_webos.o
$CC $CFLAGS $DEFS $INC -I/webos $FDK_INC -c /webos/buffered_decode.c -o $WORKDIR/obj/buffered_decode.o
$CC $CFLAGS $DEFS $INC -I/webos $FDK_INC -I/webos/output/alac/include -c /webos/live_audio.c -o $WORKDIR/obj/live_audio.o

$CC $CFLAGS $DEFS $INC -I/webos -c /webos/buffered_output.c -o $WORKDIR/obj/buffered_output.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/buffered_player.c -o $WORKDIR/obj/buffered_player.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/buffered_worker.c -o $WORKDIR/obj/buffered_worker.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/buffered_sink.c -o $WORKDIR/obj/buffered_sink.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/music_status.c -o $WORKDIR/obj/music_status.o
$CC $CFLAGS $DEFS $INC -I/webos -c /webos/volume_watch.c -o $WORKDIR/obj/volume_watch.o
if [ "$RPIPLAY_WITH_ALAC" = 1 ]; then
    $CC $CFLAGS $DEFS $INC -I/webos -isystem "$ALAC_DIR/include" -c /webos/buffered_alac.c -o $WORKDIR/obj/buffered_alac.o
    $CC $CFLAGS $DEFS $INC -I/webos -isystem "$ALAC_DIR/include" -c /webos/realtime_music.c -o $WORKDIR/obj/realtime_music.o
    $CC $CFLAGS $DEFS $INC -I/webos -isystem "$ALAC_DIR/include" -c /webos/realtime_view.c -o $WORKDIR/obj/realtime_view.o
fi

# Compile glibc compat shims (getentropy, explicit_bzero for glibc <2.25)
echo "  glibc compat shims..."
$CC $CFLAGS -c /webos/glibc_compat.c -o $WORKDIR/obj/glibc_compat.o
$CC $CFLAGS $DEFS $INC -I/webos -std=gnu99 -c /webos/webos_bus.c -o $WORKDIR/obj/webos_bus.o
$CC $CFLAGS $DEFS $INC -I/webos -std=gnu99 -c /webos/dial.c -o $WORKDIR/obj/dial.o

# Compile main
echo "  main..."
$CXX $CXXFLAGS $DEFS $INC -c /src/rpiplay.cpp -o $WORKDIR/obj/rpiplay.o

. /webos/gst-stubs.sh

echo "=== Linking (SDK: glibc 2.12, static libstdc++/libgcc) ==="

# Link order matters: objects, then static libs (OpenSSL, libplist), the
# GStreamer stubs (--no-as-needed keeps NEEDED entries so the TV resolves
# them at runtime), then the maths/pthread/dl system libs.
$CXX $CFLAGS -o "$binary" \
    $WORKDIR/obj/*.o \
    $ALAC_LIBS \
    -L$OPENSSL_DIR/lib -lcrypto \
    -L$PLIST_DIR/lib -lplist-2.0 \
    -L/deps/stub-libs -Wl,--no-as-needed \
    -lgstreamer-1.0 -lgstapp-1.0 -lgstvideo-1.0 -lgobject-2.0 -lglib-2.0 \
    -Wl,--as-needed \
    -static-libstdc++ -static-libgcc \
    -lm -lpthread -ldl

echo ""
echo "=== Build complete ==="
# `file` is not in the ubuntu image; readelf is (and says more)
arm-webos-linux-gnueabi-readelf -h "$binary" | grep -E "Magic|Machine|Type"
arm-webos-linux-gnueabi-size "$binary"
echo ""
echo "=== Dynamic dependencies ==="
arm-webos-linux-gnueabi-readelf -d "$binary" | grep NEEDED
echo ""
echo "=== Glibc version requirements ==="
arm-webos-linux-gnueabi-readelf -V "$binary" 2>/dev/null | grep -A1 "Version:" || echo "(none found)"
arm-webos-linux-gnueabi-objdump -T "$binary" 2>/dev/null | grep GLIBC | sort -t@ -k2 -V | tail -20 || true
'


echo ""
echo "=== Output ==="
ls -la "$BINARY_DIR/rpiplay"
echo "Binary ready at: $BINARY_DIR/rpiplay"
if [ "${RPIPLAY_PACKAGE_INTEGRATED:-0}" = 1 ]; then
    bash "$SCRIPT_DIR/build-classic.sh"
fi
