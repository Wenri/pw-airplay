# AGENTS.md

Notes for coding agents and contributors working on this repository.

## Overview

`pw-airplayd` provides native PipeWire `Audio/Sink` nodes for AirPlay 2
speakers and HomePod stereo pairs using `music-assistant/airplay-cli`
(`cliairplay >= 0.5.20`) as its per-speaker streaming and shared-PTPv2 engine.

- System service (`airptpd.service`): runs `cliairplay --ptp-daemon` (shared
  master PTPv2 clock on UDP `319`/`320` + `/dev/shm/cliairplay-ptp`).
- User service (`pw-airplay.service`): runs `pw-airplayd`, which browses
  `_airplay._tcp` via Avahi, exposes PipeWire sinks (`48 kHz / S32_LE` 24-bit
  by default), paces PCM into `cliairplay --ptp-shared` children on demand,
  syncs multi-speaker playback via `START_UNIX_MS`, serves token-checked DACP
  volume callbacks, and bridges MPRIS Now Playing metadata & remote commands.

## Layout

| Path | Contents |
|---|---|
| `src/pw-airplayd.c` | main loop, sink reconciliation, stereo-pair channel assignment, idle release, `--list`/`--pair` |
| `src/sink.c` | PipeWire `Audio/Sink` (`S32_LE` 24-bit / `S16_LE` 16-bit), `CLOCK_MONOTONIC` driver, volume & `ProcessLatency` |
| `src/engine.c` | `512 KiB` ring buffer + 5 ms RT pacer fanning out to `cliairplay` stdin pipes with `(L, L)` / `(R, R)` routing |
| `src/backend.c` | `cliairplay --ptp-shared` process lifecycle, shared `START_UNIX_MS` alignment, warm pause/resume, DACP TCP listener |
| `src/state.c` | persistent `0600` store (`~/.local/share/pw-airplay/state.conf`) for `dacp_id`, speaker volumes, and HAP credentials |
| `src/mdns.c` | Avahi `_airplay._tcp` AirPlay 2 resolver with per-speaker outbound IPv4 route probe and `PW_AIRPLAY_TEST_SPEAKERS` hook |
| `src/mpris.c` | `sd-bus` MPRIS client |
| `src/nowplaying.c` | PipeWire link-to-process player matching, async artwork fetcher, single-batch `SENDMETA` updates |
| `src/config.c` | configuration parser and stereo-pair Left/Right channel inference |
| `tests/run.py`, `tests/mock_cliairplay.py`, `tests/mock_player.py` | end-to-end ASan + UBSan test suite without real speakers |
| `flake.nix`, `nix/` | Nix flake (`airplay-cli`, `pw-airplayd`, `nixosModules`, `homeModules`) |

## Building & Verification

```sh
make
```

Every change must compile with zero warnings under GCC `-fanalyzer`:

```sh
for f in src/*.c; do
	gcc -std=gnu11 -fanalyzer -Wall -Wextra -Wno-unused-parameter \
	    -Wno-missing-field-initializers \
	    $(pkg-config --cflags libpipewire-0.3 libcurl avahi-client libsystemd) \
	    -c "$f" -o /dev/null
done
```

Shell scripts must pass `sh -n`, and the end-to-end sanitizer test suite must
pass completely:

```sh
python3 -I tests/run.py
```
