#!/bin/bash
# Build only the static ALAC and Dolby Digital (Plus) decoders from build-media.sh's source cache.
# The host needs the rpiplay-webos-builder image and the pinned FFmpeg archive.
set -euo pipefail
cd "$(dirname "$0")"
archive=output/media/src/ffmpeg-8.1.4.tar.xz
if ! test -f "$archive"; then
    echo "Missing $archive. Populate the FFmpeg cache with webos-build/build-media.sh." >&2
    exit 1
fi
echo "8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac  $archive" | shasum -a 256 -c -
mkdir -p output/alac
docker run --rm --network none -v "$PWD/output/media/src:/deps-src:ro" \
    -v "$PWD/output/alac:/out" rpiplay-webos-builder bash -ec '
cd /tmp
tar xf /deps-src/ffmpeg-8.1.4.tar.xz
cd ffmpeg-8.1.4
target=arm-webos-linux-gnueabi
./configure --prefix=/out --enable-cross-compile --arch=arm --cpu=cortex-a9 \
    --target-os=linux --cross-prefix=$target- \
    --extra-cflags="$TCFLAGS -fno-stack-protector -ffunction-sections -fdata-sections" \
    --disable-everything --disable-programs --disable-doc --disable-debug --disable-autodetect \
    --disable-network --disable-avdevice --disable-avformat --disable-avfilter \
    --disable-swscale --disable-swresample --disable-armv6 --disable-neon --disable-vfp \
    --disable-shared --enable-static --enable-small --enable-decoder=alac,ac3,eac3
make -j6 install-libs install-headers
' > output/alac/build.log 2>&1 || { tail -40 output/alac/build.log; exit 1; }
ls -lh output/alac/lib/lib{avcodec,avutil}.a
