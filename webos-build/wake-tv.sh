#!/bin/sh
# Wake an LG webOS TV from standby with a Wake-on-LAN magic packet.
#
# The TV must have network standby enabled: Settings -> Network ->
# "Mobile TV On" (a.k.a. "Turn on via mobile device") on 2015 models.
# The NIC then stays live in standby and answers to the magic packet on
# UDP 9/7; broadcasts from the LAN are enough (no router config needed).
# Verified on the 49UF850V: reachable again ~15-30 s after the packet.
#
# Usage: ./wake-tv.sh [tv-ip] [mac]
#        ./wake-tv.sh [tv-ip] [mac] --wait   also wait until ssh answers
#
# Without a MAC it uses $TV_MAC, then the one install-ipk.sh saved for that
# address in ~/.config/rpiplay, then this computer's ARP table.
set -e

TV="${1:-192.168.1.50}"
MAC="${2:-}"
WAIT=0
for a in "$@"; do [ "$a" = "--wait" ] && WAIT=1; done
is_mac() { echo "$1" | grep -Eqi '^([0-9a-f]{2}:){5}[0-9a-f]{2}$'; }
is_mac "$MAC" || MAC=${TV_MAC:-}
is_mac "$MAC" || MAC=$(cat "$HOME/.config/rpiplay/mac-$TV" 2>/dev/null || true)
# macOS drops leading zeros (1:2:3:...), so pad each part
is_mac "$MAC" || MAC=$(arp -n "$TV" 2>/dev/null | grep -Eoi '([0-9a-f]{1,2}:){5}[0-9a-f]{1,2}' | head -1 |
    awk -F: '{for (i = 1; i <= NF; i++) printf "%s%s", (length($i) < 2 ? "0" $i : $i), (i < NF ? ":" : "\n")}')
is_mac "$MAC" || { echo "no MAC address known for $TV; usage: $0 <tv-ip> <mac>" >&2; exit 1; }

python3 - "$MAC" "$TV" <<'PY'
import socket, binascii, sys, time
mac = binascii.unhexlify(sys.argv[1].replace(":", ""))
tv_ip = sys.argv[2]
subnet = ".".join(tv_ip.split(".")[:3]) + ".255"
data = b"\xff" * 6 + mac * 16
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
for host, port in [(subnet, 9), ("255.255.255.255", 9), (subnet, 7)]:
    try:
        s.sendto(data, (host, port))
    except OSError:
        pass
    time.sleep(0.15)
print("wake packet sent (%s via %s)" % (sys.argv[1], subnet))
PY

if [ "$WAIT" = "1" ]; then
    # the boot chain needs ~30-150 s after the NIC returns; be patient
    for _ in $(seq 1 30); do
        nc -z -G 2 "$TV" 22 2>/dev/null && { echo "tv reachable"; exit 0; }
        sleep 10
    done
    echo "tv still unreachable after 300 s" >&2
    exit 1
fi
