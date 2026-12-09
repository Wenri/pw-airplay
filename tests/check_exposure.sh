#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Checks what a running pw-airplay installation exposes on the network and on
# disk. Makes no sound: it only sends requests that must be refused.
set -u

PORT="${PORT:-3689}"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/pw-airplay"
RUNTIME="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/pw-airplay"
LAN_IP="$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')"
failed=0

pass() { printf 'PASS %s\n' "$*"; }
fail() { printf 'FAIL %s\n' "$*"; failed=1; }

status() {
	curl -s -o /dev/null -w '%{http_code}' --max-time 3 "$@"
}

[ -n "$LAN_IP" ] || { echo "no LAN address found"; exit 1; }

code=$(status "http://$LAN_IP:$PORT/")
[ "$code" = 403 ] && pass "DACP root without Active-Remote refused ($code)" || fail "DACP root: $code"

code=$(status "http://$LAN_IP:$PORT/ctrl-int/1/playpause")
[ "$code" = 403 ] && pass "DACP command without Active-Remote refused ($code)" || fail "DACP without token: $code"

code=$(status -H 'Active-Remote: 12345' "http://$LAN_IP:$PORT/ctrl-int/1/playpause")
[ "$code" = 403 ] && pass "DACP command with forged Active-Remote refused ($code)" || fail "DACP forged token: $code"

for path in "$DATA" "$RUNTIME"; do
	[ -d "$path" ] || continue
	mode=$(stat -c %a "$path" 2>/dev/null)
	[ "$mode" = 700 ] && pass "$path is private ($mode)" || fail "$path mode $mode"
done

if [ -f "$DATA/state.conf" ]; then
	mode=$(stat -c %a "$DATA/state.conf" 2>/dev/null)
	[ "$mode" = 600 ] && pass "$DATA/state.conf (credentials/volumes) is private ($mode)" || fail "state.conf mode $mode"
fi

echo
echo "Listening sockets:"
ss -Hltunp 2>/dev/null | grep -E 'pw-airplayd|cliairplay' | awk '{print "  " $1, $5}' | sort -u

exit $failed
