#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
out="$PWD/output/media"
if ! test -f "$out/vod-libs/libavformat/libavformat.a"; then
    bash build-media.sh --vod-tools
fi
docker run --rm --network none --pull never -v "$PWD:/src:ro" -v "$out:/out" rpiplay-webos-builder bash -ec '
cd /out/vod-libs
arm-webos-linux-gnueabi-gcc $TCFLAGS -mfloat-abi=softfp -fno-stack-protector -O2 -std=c11 -Wall -Wextra -Werror \
    -I. /src/smp_vod_mux.c -Wl,--gc-sections -Wl,--start-group libavformat/libavformat.a \
    libavcodec/libavcodec.a libavutil/libavutil.a libopus.a -Wl,--end-group -lm -lpthread -ldl \
    -static-libgcc -o /out/smp-vod-mux
arm-webos-linux-gnueabi-readelf -d /out/smp-vod-mux | grep NEEDED
'
