#!/bin/sh
# Build com.rpiplay.airplay_<version>_all.ipk: the web app from webos-build/app
# plus the rpiplay binary (in bin/) and rpiplay-start.sh, so a single file
# contains everything needed to run. Installing it (rather than copying files
# over the app dir) makes the application manager re-read appinfo.json.
#
# Usage: ./webos-build/package-app.sh                      # build only -> output/
#        ./webos-build/package-app.sh install [tv-ip] [ssh-key]
#                                                          # build, then install
#                                                          # on the TV (install-ipk.sh)
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_ID=com.rpiplay.airplay
VERSION=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$SCRIPT_DIR/app/appinfo.json")
OUTDIR="$SCRIPT_DIR/output"
BIN="$OUTDIR/rpiplay"
if [ "${RPIPLAY_PACKAGE_INTEGRATED:-0}" = 1 ]; then
    OUTDIR="$OUTDIR/integrated"
    VERSION=1.5.40
    BIN="$OUTDIR/rpiplay"
fi
OUT="$OUTDIR/${APP_ID}_${VERSION}_all.ipk"
[ -f "$BIN" ] || { echo "no $BIN - run ./webos-build/build.sh first"; exit 1; }
if [ ! -x "$SCRIPT_DIR/output/media/ffmpeg" ] || [ "$SCRIPT_DIR/build-media.sh" -nt "$SCRIPT_DIR/output/media/ffmpeg" ]; then
    bash "$SCRIPT_DIR/build-media.sh"
fi
mkdir -p "$SCRIPT_DIR/output"
# Under the project dir (not /var/folders) so Docker Desktop can mount it
WORK=$(mktemp -d "$SCRIPT_DIR/output/.ipk.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

APP="$WORK/data/usr/palm/applications/$APP_ID"
SVC_ID=$APP_ID.service
SVC="$WORK/data/usr/palm/services/$SVC_ID"
mkdir -p "$APP/bin" "$SVC" "$WORK/data/usr/palm/packages/$APP_ID" "$WORK/control"
cp "$SCRIPT_DIR"/app/* "$APP/"
cp "$SCRIPT_DIR/rpiplay-start.sh" "$APP/rpiplay-start.sh"
# One copy of the binary, in the service: without root the service can only
# run what is inside its own folder. The rooted path finds it there too.
cp "$SCRIPT_DIR"/service/* "$SVC/"
cp "$BIN" "$SVC/rpiplay"
if [ "${RPIPLAY_PACKAGE_INTEGRATED:-0}" = 1 ]; then
    CLASSIC="$SCRIPT_DIR/output/classic"
    mkdir "$SVC/classic"
    for file in shairport-sync libconfig.so.15 classic.conf COPYING LICENSES COPYING.popt; do
        cp "$CLASSIC/$file" "$SVC/classic/$file"
    done
    chmod 755 "$SVC/classic" "$SVC/classic/shairport-sync"
    chmod 644 "$SVC/classic/classic.conf" "$SVC/classic/libconfig.so.15"
    # Change the staged beta only. Keep the stable package's AP1 and
    # Developer Mode defaults and honour saved modes on upgraded sets.
    python3 -I - "$VERSION" "$APP" "$SVC" <<'PY'
import json, pathlib, sys
app, svc = map(pathlib.Path, sys.argv[2:])
for path in (app/'appinfo.json', svc/'package.json'):
    values = json.loads(path.read_text())
    values["version"] = sys.argv[1]
    if path.name == 'appinfo.json':
        values['title'] = 'RPiPlay Beta (root required)'
    path.write_text(json.dumps(values, indent=4) + "\n")
def change(path, old, new):
    text = path.read_text()
    if text.count(old) != 1:
        raise SystemExit(f'Unexpected beta profile template in {path.name}')
    path.write_text(text.replace(old, new))
change(app/'index.html', 'setting("airplayMode", "ap1")', 'setting("airplayMode", "hybrid")')
change(app/'index.html', 'AirPlay 1 (current)', 'AirPlay 1 only')
change(app/'index.html', 'var CLASSIC_AVAILABLE = false;', 'var CLASSIC_AVAILABLE = true;')
change(app/'rpiplay-start.sh', 'CLASSIC_AVAILABLE=0', 'CLASSIC_AVAILABLE=1')
change(app/'rpiplay-start.sh', '${mode:-ap1}', '${mode:-hybrid}')
change(svc/'service.js', "var mode = 'ap1';", "var mode = 'hybrid';")
change(svc/'service.js', 'var ROOT_REQUIRED = false;', 'var ROOT_REQUIRED = true;')
PY
fi
mkdir -p "$SVC/perch"
cp "$SCRIPT_DIR/perch-vod.js" "$SCRIPT_DIR/hls-ts.js" "$SCRIPT_DIR/alac-url.js" "$SCRIPT_DIR/alac-info.js" "$SCRIPT_DIR/hls-master.js" "$SCRIPT_DIR/mp4-index.js" "$SCRIPT_DIR/fcup.js" "$SCRIPT_DIR/output/media/ffmpeg" "$SVC/perch/"
CA=${CA_BUNDLE:-/etc/ssl/cert.pem}                      # macOS
[ -f "$CA" ] || CA=/etc/ssl/certs/ca-certificates.crt   # Debian, Ubuntu
cp "$CA" "$SVC/perch/ca.pem"
chmod 755 "$SVC/perch/ffmpeg"
chmod 755 "$SVC/rpiplay" "$APP/rpiplay-start.sh"
rmdir "$APP/bin"
cat > "$WORK/data/usr/palm/packages/$APP_ID/packageinfo.json" <<EOF
{
    "id": "$APP_ID",
    "version": "$VERSION",
    "app": "$APP_ID",
    "services": ["$SVC_ID"]
}
EOF
cat > "$WORK/control/control" <<EOF
Package: $APP_ID
Version: $VERSION
Section: misc
Priority: optional
Architecture: all
Installed-Size: 1
Description: AirPlay mirroring receiver (RPiPlay) for LG webOS
webOS-Package-Format-Version: 2
webOS-Packager-Version: x
EOF
printf '2.0\n' > "$WORK/debian-binary"

# The TV's opkg can't read macOS bsdtar (pax) archives, so build the
# tarballs with GNU tar (root-owned) in the container
docker run --rm -v "$WORK:/w" rpiplay-webos-builder sh -c '
    cd /w &&
    tar -C control --format=gnu --owner=0 --group=0 -czf control.tar.gz . &&
    tar -C data --format=gnu --owner=0 --group=0 -czf data.tar.gz .'

# Debian-style ar archive: member names without GNU ar's trailing "/",
# which the TV's ar/opkg reject ("unrecognized file type")
python3 -I - "$WORK/pkg.ipk" "$WORK/debian-binary" "$WORK/control.tar.gz" "$WORK/data.tar.gz" <<'PY'
import os, sys, time
with open(sys.argv[1], "wb") as out:
    out.write(b"!<arch>\n")
    for path in sys.argv[2:]:
        data = open(path, "rb").read()
        hdr = "%-16s%-12d%-6d%-6d%-8s%-10d`\n" % (
            os.path.basename(path), int(time.time()), 0, 0, "100644", len(data))
        out.write(hdr.encode())
        out.write(data)
        if len(data) % 2:
            out.write(b"\n")
PY
cp "$WORK/pkg.ipk" "$OUT"
echo "built $OUT"

[ "$1" = "install" ] || exit 0

# Install, chmod, boot hook, start
exec "$SCRIPT_DIR/install-ipk.sh" "$OUT" "${2:-192.168.1.50}" "$3"
