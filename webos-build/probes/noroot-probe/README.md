# No-root probe (2026-12-11)

Throwaway dev-mode app (web page + node JS service) used on the 49UF850V
(webOS 2.2.3) to find out what RPiPlay could do without root. Results are
in `webos-build/TODO.md` on `webos-port` ("No-root mode: probe results").

To rebuild: copy `bin/rpiplay` from a release ipk to
`data/usr/palm/services/com.rpiplay.probe.service/rpiplay`, then package
`control/` and `data/` as an ipk (GNU tar format, root-owned, Debian `ar`
without trailing slashes - see `package-app.sh`). Install with
`luna://com.webos.appInstallService/dev/install`; the page reports every
result to `http://127.0.0.1:7737/` (shows up in `/tmp/rpiplay.log` while
the root RPiPlay runs) and on screen.

Note: an app without `"icon"` in appinfo.json installs but is never
registered by the webOS 2.2 app manager ("not found OR Unsupported
Application Type").
