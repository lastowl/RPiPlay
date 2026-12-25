#!/bin/bash
# Extra AirPlay 1 audio destination for the integrated private beta.
set -euo pipefail
cd "$(dirname "$0")"
dest="$PWD/output/classic"
mkdir -p "$dest/src"
fetch() {
    local file="$dest/src/$1"
    if [ ! -f "$file" ]; then
        curl -fLsS --retry 2 "$2" -o "$file.part"
        mv "$file.part" "$file"
    fi
    test "$(shasum -a 256 "$file" | cut -d' ' -f1)" = "$3"
}
fetch classic59.tgz https://codeload.github.com/mikebrady/shairport-sync/tar.gz/43e54632377e80e9486aa09a9cadcc057bf50c3e \
    0953f210e3e848a920ca5702a534df766574471c3112b3851f7ccb98d6d5f93d
fetch popt.tar.gz https://ftp.osuosl.org/pub/rpm/popt/releases/popt-1.x/popt-1.19.tar.gz \
    c25a4838fc8e4c1c8aacb8bd620edb3084a3d63bf8987fdad3ca2758c63240f9
archive=output/media/src/ffmpeg-8.1.4.tar.xz
# On a clean build the integrated receiver is built before package-app.sh
# would normally prepare the common media tools and their source archive.
if [ ! -f "$archive" ]; then
    bash ./build-media.sh
fi
echo "8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac  $archive" | shasum -a 256 -c -
docker run --rm --network none --pull never -v "$dest/src:/in:ro" -v "$dest:/out" \
    -v "$PWD/..:/receiver:ro" rpiplay-webos-builder bash -ec '
set -e
export CC=arm-webos-linux-gnueabi-gcc
export CFLAGS="-O2 -march=armv7-a -mfloat-abi=soft -fno-stack-protector"
cd /tmp
if [ ! -f /out/ffmpeg/.ready ]; then
    tar xf /receiver/webos-build/output/media/src/ffmpeg-8.1.4.tar.xz
    cd ffmpeg-8.1.4
    ./configure --prefix=/out/ffmpeg --enable-cross-compile --arch=arm --cpu=cortex-a9 \
      --target-os=linux --cross-prefix=arm-webos-linux-gnueabi- \
      --extra-cflags="$CFLAGS -ffunction-sections -fdata-sections" \
      --disable-everything --disable-programs --disable-doc --disable-debug --disable-autodetect \
      --disable-network --disable-avdevice --disable-avfilter --disable-swscale \
      --disable-armv6 --disable-neon --disable-vfp --disable-shared --enable-static \
      --enable-small --enable-decoder=alac,pcm_s16be,pcm_s16le
    make -j6 install-libs install-headers
    touch /out/ffmpeg/.ready
    cd /tmp
fi
tar -xf /in/popt.tar.gz
cd popt-1.19
./configure --host=arm-webos-linux-gnueabi --prefix=/tmp/popt --disable-shared --disable-nls
make -j4 install
mkdir /tmp/ss
tar xf /in/classic59.tgz -C /tmp/ss --strip-components=1
cd /tmp/ss
cp /receiver/webos-build/classic-pulse.c audio_pa.c
cp /receiver/webos-build/buffered_sink.h .
$CC $CFLAGS -ffunction-sections -fdata-sections -c /receiver/webos-build/buffered_sink.c -o /tmp/sink.o
cp /receiver/webos-build/classic-mdns.c mdns/mdns_external.c
sed -i "/^    \&mdns_external_dns_sd,/d" mdns/mdns.c
$CC $CFLAGS -ffunction-sections -fdata-sections -I/receiver/lib -c /receiver/webos-build/classic-publish.c -o /tmp/publish.o
autoreconf -fi
export CPPFLAGS="-I/tmp/popt/include -I/deps/openssl-arm/include -I/out/ffmpeg/include"
export LDFLAGS="-L/tmp/popt/lib -L/deps/openssl-arm/lib -L/out/ffmpeg/lib"
for lib in libavutil libavcodec libavformat libswresample; do
    export "${lib}_CFLAGS=-I/out/ffmpeg/include" "${lib}_LIBS=-l${lib#lib}"
done
export LIBS="-ldl -lpthread -lrt -lm"
./configure --host=arm-webos-linux-gnueabi --without-pkg-config --with-ssl=openssl --with-external-mdns --with-pulseaudio
echo "shairport_sync_LDADD += /tmp/publish.o /tmp/sink.o -ldl -Wl,--gc-sections" >>Makefile
make -j4
arm-webos-linux-gnueabi-strip shairport-sync
arm-webos-linux-gnueabi-readelf -d shairport-sync | grep NEEDED
cp shairport-sync /out/
cp -L $($CC -print-sysroot)/usr/lib/libconfig.so.15 /out/

cp COPYING LICENSES /out/
cp /tmp/popt-1.19/COPYING /out/COPYING.popt
'
cp classic.conf "$dest/"
