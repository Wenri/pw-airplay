#!/bin/sh
# pw-airplay - system part, run once as root:
#  - airptpd (cliairplay --ptp-daemon), the shared PTPv2 clock AirPlay 2
#    speakers synchronise to on privileged UDP ports 319/320.
#  - firewall: allow UDP 319/320.
set -eu

if [ "$(id -u)" -ne 0 ]; then
	echo "run as root: sudo $0" >&2
	exit 1
fi

SRC="$(cd "$(dirname "$0")" && pwd)"
CLIAIRPLAY_BIN="${CLIAIRPLAY_BIN:-$(command -v cliairplay || echo /usr/local/bin/cliairplay)}"

if [ ! -x "$CLIAIRPLAY_BIN" ]; then
	echo "cliairplay not found at $CLIAIRPLAY_BIN" >&2
	exit 1
fi

if [ "$CLIAIRPLAY_BIN" != "/usr/local/bin/cliairplay" ]; then
	install -Dm755 "$CLIAIRPLAY_BIN" /usr/local/bin/cliairplay
	command -v restorecon >/dev/null 2>&1 && restorecon /usr/local/bin/cliairplay || true
fi
install -Dm644 "$SRC/systemd/airptpd.service" /etc/systemd/system/airptpd.service
systemctl daemon-reload
systemctl enable --now airptpd.service

if command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
	firewall-cmd --permanent --add-service=ptp
	firewall-cmd --reload
fi

systemctl --no-pager --lines=0 status airptpd.service
echo "Shared PTPv2 clock service (airptpd) installed."
