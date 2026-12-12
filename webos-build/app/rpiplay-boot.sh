#!/bin/sh
# Boot entry for the Homebrew Channel's /var/lib/webosbrew/init.d, linked
# there as 60-rpiplay. run-parts waits for each script, so the supervisor is
# started in the background. Does nothing once the app is gone.
SUP=/media/developer/apps/usr/palm/applications/com.rpiplay.airplay/rpiplay-start.sh
[ -x "$SUP" ] || exit 0
LD_PRELOAD="" nohup "$SUP" >/dev/null 2>&1 </dev/null &
exit 0
