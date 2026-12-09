#!/bin/sh
# pw-airplay - per-user install: pw-airplayd, configuration and systemd user
# service. Requires cliairplay (>= 0.5.20, music-assistant/airplay-cli) on PATH
# or passed via CLIAIRPLAY_BIN=.... The system-wide PTPv2 clock service is
# installed once via install-system.sh.
set -eu

PREFIX="${PREFIX:-$HOME/.local}"
CLIAIRPLAY_BIN="${CLIAIRPLAY_BIN:-$(command -v cliairplay || echo /usr/local/bin/cliairplay)}"
SRC="$(cd "$(dirname "$0")" && pwd)"
CONF_DIR="${XDG_CONFIG_HOME:-$HOME/.config}"
UNIT_DIR="$CONF_DIR/systemd/user"

step() { printf '==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

check_deps() {
	missing=""
	for cmd in cc make pkg-config; do
		command -v "$cmd" >/dev/null 2>&1 || missing="$missing $cmd"
	done
	for mod in libpipewire-0.3 libcurl avahi-client libsystemd; do
		pkg-config --exists "$mod" 2>/dev/null || missing="$missing $mod"
	done
	[ -z "$missing" ] || die "missing build dependencies:$missing"
	[ -x "$CLIAIRPLAY_BIN" ] || die "cliairplay not found at $CLIAIRPLAY_BIN (install music-assistant/airplay-cli >= 0.5.20 or set CLIAIRPLAY_BIN)"
}

step "Checking build dependencies"
check_deps

step "Building and installing pw-airplayd"
cd "$SRC"
make CLIAIRPLAY_BIN="$CLIAIRPLAY_BIN"
make install PREFIX="$PREFIX" CLIAIRPLAY_BIN="$CLIAIRPLAY_BIN"
install -Dm644 README.md "$PREFIX/share/doc/pw-airplay/README.md"

step "Configuration"
if [ -f "$CONF_DIR/pw-airplay/pw-airplay.conf" ]; then
	echo "    keeping $CONF_DIR/pw-airplay/pw-airplay.conf"
else
	install -Dm644 config/pw-airplay.conf "$CONF_DIR/pw-airplay/pw-airplay.conf"
fi
install -Dm644 config/50-pw-airplay-no-raop.conf "$CONF_DIR/pipewire/pipewire.conf.d/50-pw-airplay-no-raop.conf"

step "systemd user service"
mkdir -p "$UNIT_DIR"
rm -f "$UNIT_DIR/pw-airplay-engine.service"
sed "s|@PREFIX@|$PREFIX|g" "systemd/pw-airplay.service" >"$UNIT_DIR/pw-airplay.service"
systemctl --user daemon-reload
systemctl --user disable --now pw-airplay-engine.service 2>/dev/null || true
systemctl --user enable --quiet pw-airplay.service
if systemctl --user is-active --quiet pw-airplay.service; then
	systemctl --user restart pw-airplay.service
	restarted=1
fi

echo
echo "Installed."
if ! systemctl is-active --quiet airptpd.service 2>/dev/null; then
	echo "  - once, as root (shared PTPv2 clock for multi-room sync, firewall ports):"
	echo "      sudo CLIAIRPLAY_BIN=$CLIAIRPLAY_BIN $SRC/install-system.sh"
fi
if [ -z "${restarted:-}" ]; then
	echo "  - restart PipeWire, then start pw-airplay:"
	echo "      systemctl --user restart pipewire pipewire-pulse wireplumber"
	echo "      systemctl --user start pw-airplay"
fi
