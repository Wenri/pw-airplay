# pw-airplay

AirPlay 2 output for PipeWire, powered by
[music-assistant/airplay-cli](https://github.com/music-assistant/airplay-cli)
(`cliairplay`). AirPlay 2 speakers on the network show up as native PipeWire
audio outputs next to built-in sound cards and are selected directly from the
desktop's sound settings.

- **48 kHz / 24-bit ALAC (`0x200000`) by default** (`SPA_AUDIO_FORMAT_S32_LE`
  in PipeWire -> 24-bit ALAC realtime AirPlay 2 stream, configurable to
  `44100` Hz / `16`-bit).
- **One output per speaker or HomePod stereo pair (`tsid`)**, with discrete
  `(L, L)` / `(R, R)` channel routing and `0 ms` shared-PTP `START_UNIX_MS`
  group anchor across paired and grouped speakers.
- **Home Theater (`psgtp=1`) aware**: only `tsid` stereo pairs adopt the group
  name (`gpn`), so an Apple TV bonded to a HomePod pair keeps its own device
  name instead of colliding with the pair's sink.
- **Deterministic A/V sync**: end-to-end AirPlay latency (`start_buffer_ms +
  pipe_start_buffer_ms + 42 ms`, `2142 ms` by default) is kept invariant across
  speaker connection and pause/resume via live-trim staging (matching OwnTone's
  `input_live_trim`) and reported to PipeWire as `ProcessLatency` so browsers
  and media players delay video to match.
- **Hardware volume in both directions**: the PipeWire slider controls the
  speaker's hardware attenuator (`VOLUME=pct`), while physical volume buttons
  on HomePods mirror back to PipeWire over a token-authenticated DACP listener.
- **Now Playing & remote control**: track title, artist, album, progress, and
  cover artwork are pushed from MPRIS over MediaRemote; play/pause/next/prev
  commands from the speakers control the desktop player, and pausing the player
  uses `cliairplay`'s warm `ACTION=PAUSE` / `ACTION=FLUSH` splice.
- **Interactive HomeKit PIN pairing**: `pw-airplayd --list` and
  `pw-airplayd --pair <speaker>` pair PIN-protected receivers (e.g. Apple TV)
  and store credentials in `~/.local/share/pw-airplay/state.conf` (`0600`).

## Architecture

```
apps --> PipeWire sink(s) --> pw-airplayd (RT pacer, mDNS, DACP, MPRIS)
                                 ├── stdin (S32_LE / S16_LE) + --cmdpipe --> cliairplay --ptp-shared (Speaker 1)
                                 └── stdin (S32_LE / S16_LE) + --cmdpipe --> cliairplay --ptp-shared (Speaker 2)
                                                                                   ▲
                                                         /dev/shm/cliairplay-ptp ──┴── cliairplay --ptp-daemon (airptpd.service, UDP 319/320)
```

Unlike the original OwnTone-based `pw-airplay`, there is **no separate
persistent `owntone` media-server daemon**, SQLite database, DAAP library, or
77k-LOC patch: `pw-airplayd` discovers `_airplay._tcp` speakers directly via
Avahi and spawns lightweight `cliairplay --ptp-shared` workers only while audio
is actively playing.

## NixOS & Home Manager

```nix
# configuration.nix
{ inputs, ... }: {
  imports = [ inputs.pw-airplay.nixosModules.pw-airplay ];
  services.avahi.enable = true;
  services.pw-airplay.enable = true; # runs cliairplay --ptp-daemon as airptpd.service
}
```

```nix
# home.nix
{ inputs, ... }: {
  imports = [ inputs.pw-airplay.homeModules.pw-airplay ];
  services.pw-airplay = {
    enable = true;
    settings = {
      sampleRate = 48000;
      bitDepth = 24;
      startBufferMs = 2000;
    };
  };
}
```

## CLI

```sh
pw-airplayd --list                # list discovered AirPlay 2 speakers and auth mode
pw-airplayd --pair "Apple TV"     # interactive HomeKit PIN pairing
pw-airplayd --print-latency       # print reported PipeWire latency in ms
```

## Tests

```sh
python3 -I tests/run.py           # ASan + UBSan end-to-end PipeWire test suite
tests/check_exposure.sh           # DACP token enforcement & 0700/0600 file checks
```

## Credits

- [superlemon57/pw-airplay](https://github.com/superlemon57/pw-airplay) for the
  original PipeWire sink, RT pacer, and MPRIS integration design.
- [music-assistant/airplay-cli](https://github.com/music-assistant/airplay-cli)
  (`cliairplay`) for the standalone AirPlay 2 48 kHz / 24-bit ALAC, shared
  PTPv2, HomeKit pairing, and MediaRemote engine.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).
