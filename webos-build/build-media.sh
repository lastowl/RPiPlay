#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
case "${1:-}" in ''|--vod-tools) ;; *) echo "Usage: $0 [--vod-tools]" >&2; exit 2 ;; esac
mode=${1:-}
mkdir -p output/media/src
src=output/media/src
fetch() {
    if ! test -f "$src/$1"; then
        curl --fail --location --proto '=https' "$2/$1" -o "$src/$1.part"
        mv "$src/$1.part" "$src/$1"
    fi
    echo "$3  $src/$1" | shasum -a 256 -c -
}
fetch ffmpeg-8.1.4.tar.xz https://ffmpeg.org/releases 8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
fetch opus-1.6.1.tar.gz https://downloads.xiph.org/releases/opus 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
docker run --rm --network none -e MEDIA_MODE="$mode" -v "$PWD/output/media:/out" rpiplay-webos-builder bash -ec '
cd /tmp
tar xf /out/src/opus-1.6.1.tar.gz
tar xf /out/src/ffmpeg-8.1.4.tar.xz
target=arm-webos-linux-gnueabi
flags="$TCFLAGS -mfloat-abi=softfp -fno-stack-protector -ffunction-sections -fdata-sections"
cd opus-1.6.1
CC=$target-gcc CFLAGS="$flags" ./configure --host=$target --prefix=/tmp/install --enable-fixed-point --disable-asm --disable-intrinsics --disable-extra-programs --disable-doc --disable-shared --disable-rtcd
make -j6 install
cd ../ffmpeg-8.1.4
export PKG_CONFIG_LIBDIR=/tmp/install/lib/pkgconfig
./configure --enable-cross-compile --arch=arm --cpu=cortex-a9 --target-os=linux --cross-prefix=$target- \
  --extra-cflags="$flags" --extra-ldflags="-Wl,--gc-sections" --pkg-config=/usr/bin/pkg-config --pkg-config-flags=--static \
  --disable-everything --disable-doc --disable-debug --disable-autodetect --disable-ffprobe --disable-ffplay \
  --disable-avdevice --disable-swscale --disable-armv6 --disable-neon --disable-vfp \
  --enable-ffmpeg --enable-libopus --enable-encoder=libopus,vorbis,pcm_s16le,pcm_s24le --enable-decoder=aac_fixed,aac,alac \
  --enable-parser=aac,vp9,opus,h264 --enable-demuxer=hls,mov,matroska --enable-muxer=webm,hls,mpegts,adts,pcm_s16le,pcm_s24le \
  --enable-protocol=file,http,tcp,pipe --enable-filter=aresample,aformat,anull,atrim \
  --enable-bsf=setts,vp9_superframe,extract_extradata,h264_mp4toannexb,noise || { tail -60 ffbuild/config.log; exit 1; }
if test "$MEDIA_MODE" = --vod-tools; then
    make -j6 libavformat/libavformat.a libavcodec/libavcodec.a libavutil/libavutil.a
    mkdir -p /out/vod-libs
    for name in libavformat libavcodec libavutil; do
        mkdir -p /out/vod-libs/$name
        cp $name/*.h $name/$name.a /out/vod-libs/$name/
    done
    cp /tmp/install/lib/libopus.a /out/vod-libs/
    exit
fi
make -j6 ffmpeg
cp ffmpeg /out/ffmpeg
$target-readelf -d ffmpeg | grep NEEDED
' >output/media/build.log 2>&1 || { tail -60 output/media/build.log; exit 1; }
tail -10 output/media/build.log
