# SPDX-License-Identifier: GPL-2.0-or-later
"""End-to-end tests of pw-airplayd (cliairplay backend), without real speakers.

Builds pw-airplayd with AddressSanitizer and UndefinedBehaviorSanitizer, runs
it against mock_cliairplay.py (via PW_AIRPLAY_CLIAIRPLAY and
PW_AIRPLAY_TEST_SPEAKERS) and mock_player.py (an MPRIS player), and exercises
it through PipeWire:
- standalone & HomePod stereo-pair (tsid) sink discovery
- 48 kHz / 24-bit (S32_LE) ProcessLatency and constant-rate pacing
- discrete (L, L) / (R, R) stereo-pair channel routing + 0 ms shared START_UNIX_MS
- volume in both directions (PipeWire slider -> cmdpipe VOLUME, DACP HTTP -> slider)
- DACP Active-Remote token authentication (403 on missing/forged tokens)
- Now Playing metadata, asynchronous artwork delivery, single-batch track update
- speaker remote transport commands -> MPRIS, app pause -> ACTION=PAUSE, warm resume
- sink switching, idle release, malformed input, child crash recovery
- FD / child / memory stability and zero ASan/LSan/UBSan reports

Usage: python3 -I tests/run.py [--keep] [--cycles N]
"""

import argparse
import glob
import http.client
import json
import math
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
DACP_PORT = 3799
SAMPLE_RATE = 48000
BIT_DEPTH = 24
RATE_BYTES = SAMPLE_RATE * 8  # 48 kHz stereo S32_LE
TEST_SINKS = (
    "airplay2_sink.testa",
    "airplay2_sink.testb",
    "airplay2_sink.pair-pairuuid1",
    "airplay2_sink.all",
)
SAN_FLAGS = "-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined"

results = []


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + (f"  ({detail})" if detail else ""), flush=True)
    return ok


def wait_for(fn, timeout, interval=0.15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = fn()
        if value:
            return value
        time.sleep(interval)
    return fn()


class Env:
    def __init__(self, args):
        self.args = args
        self.dir = tempfile.mkdtemp(prefix="pw-airplay-test-")
        self.data = os.path.join(self.dir, "data")
        self.mock_dir = os.path.join(self.dir, "mock")
        os.makedirs(self.data, exist_ok=True)
        os.makedirs(self.mock_dir, exist_ok=True)
        self.procs = {}

    def path(self, *p):
        return os.path.join(self.dir, *p)

    def build(self, sanitize=True):
        build = self.path("build-san" if sanitize else "build")
        shutil.copytree(os.path.join(REPO, "src"), os.path.join(build, "src"))
        shutil.copy(os.path.join(REPO, "Makefile"), build)
        mock_bin = os.path.join(HERE, "mock_cliairplay.py")
        flags = [f"CLIAIRPLAY_BIN={mock_bin}"]
        if sanitize:
            flags += [f"CFLAGS={SAN_FLAGS}", "LDFLAGS=-fsanitize=address,undefined"]
        subprocess.run(["make", "-s", "-C", build] + flags, check=True)
        return os.path.join(build, "pw-airplayd")

    def start(self, name, cmd, env=None, log=True):
        out = open(self.path(name + ".log"), "w") if log else subprocess.DEVNULL
        self.procs[name] = subprocess.Popen(
            cmd, stdout=out, stderr=subprocess.STDOUT,
            env={**os.environ, **(env or {})},
        )

    def stop(self, name, sig=signal.SIGTERM, timeout=15):
        p = self.procs.pop(name, None)
        if not p:
            return None
        p.send_signal(sig)
        try:
            return p.wait(timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            return p.wait()

    def cleanup(self):
        for name in list(self.procs):
            self.stop(name)
        if not self.args.keep:
            shutil.rmtree(self.dir, ignore_errors=True)
        else:
            print("kept", self.dir)


def mock_sessions(env, name=None, active_only=False):
    out = []
    for path in sorted(glob.glob(os.path.join(env.mock_dir, "proc-*.json"))):
        try:
            with open(path) as f:
                d = json.load(f)
        except Exception:
            continue
        if name and d.get("name") != name:
            continue
        if active_only and d.get("exited"):
            continue
        out.append(d)
    out.sort(key=lambda s: s["pid"])
    return out


def latest_session(env, name, active_only=True):
    s = mock_sessions(env, name=name, active_only=active_only)
    return s[-1] if s else None


def inject_stdout(env, line, pid=None):
    with open(os.path.join(env.mock_dir, "inject.jsonl"), "a") as f:
        f.write(json.dumps({"pid": pid, "line": line}) + "\n")


def dacp_get(path, token=None):
    headers = {"Active-Remote": str(token)} if token is not None else {}
    conn = http.client.HTTPConnection("127.0.0.1", DACP_PORT, timeout=3)
    try:
        conn.request("GET", path, headers=headers)
        resp = conn.getresponse()
        resp.read()
        return resp.status
    finally:
        conn.close()


def player(env, line):
    with open(env.path("player.ctl"), "w") as f:
        f.write(line + "\n")


def player_calls(env):
    try:
        with open(env.path("player-calls.jsonl")) as f:
            return [json.loads(l)["call"] for l in f]
    except FileNotFoundError:
        return []


def pw_nodes():
    dump = json.loads(subprocess.run(["pw-dump"], capture_output=True, text=True).stdout)
    nodes = {}
    for o in dump:
        info = o.get("info") or {}
        props = info.get("props") or {}
        name = props.get("node.name", "")
        if o.get("type", "").endswith("Node") and name in TEST_SINKS:
            nodes[name] = (o["id"], info)
    return nodes


def daemon_resources(env, name="daemon"):
    pid = env.procs[name].pid
    with open(f"/proc/{pid}/status") as f:
        rss = next(int(l.split()[1]) for l in f if l.startswith("VmRSS"))
    fds = {}
    for fd in os.listdir(f"/proc/{pid}/fd"):
        try:
            fds[fd] = os.readlink(f"/proc/{pid}/fd/{fd}")
        except OSError:
            pass
    return rss, fds


def sink_volume(node_id):
    out = subprocess.run(["wpctl", "get-volume", str(node_id)], capture_output=True, text=True).stdout
    return float(out.split()[1]) if out.startswith("Volume:") else None


def play_to(env, node_name):
    player(env, f"target {node_name}")
    player(env, "play")


def make_left_only_wav(path, seconds=3):
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(48000)
        frames = bytearray()
        for i in range(48000):
            lv = int(0.25 * 32767 * math.sin(2 * math.pi * 480 * i / 48000))
            frames += struct.pack("<hh", lv, 0)
        for _ in range(seconds):
            w.writeframes(frames)


def run(env, args):
    binary = env.build()

    speakers_tsv = env.path("speakers.tsv")
    with open(speakers_tsv, "w") as f:
        f.write(
            "testa\tTest A\t127.0.0.1\t7001\t-\t-\t1\t0\n"
            "testb\tTest B\t127.0.0.1\t7002\t-\t-\t1\t0\n"
            "pairl\tPodLeft\t127.0.0.1\t7003\tTestPair\tpairuuid1\t1\t0\n"
            "pairr\tPodRight\t127.0.0.1\t7004\tTestPair\tpairuuid1\t0\t0\n"
        )

    # Pre-seed state.conf with 40% volume on testa
    state_dir = os.path.join(env.data, "pw-airplay")
    os.makedirs(state_dir, mode=0o700, exist_ok=True)
    with open(os.path.join(state_dir, "state.conf"), "w") as f:
        f.write("dacp_id = 0123456789ABCDEF\n\n[device \"testa\"]\nname = Test A\nvolume = 40\n")

    conf = env.path("pw-airplay.conf")
    with open(conf, "w") as f:
        f.write(
            f"dacp_port = {DACP_PORT}\n"
            "sample_rate = 48000\n"
            "bit_depth = 24\n"
            "idle_timeout = 3\n"
            "pause_timeout = 8\n"
            "all_speakers_name = pw-airplay test all\n"
        )

    common_env = {
        "XDG_DATA_HOME": env.data,
        "PW_AIRPLAY_TEST_SPEAKERS": speakers_tsv,
        "PW_AIRPLAY_CLIAIRPLAY": os.path.join(HERE, "mock_cliairplay.py"),
        "PW_AIRPLAY_MOCK_DIR": env.mock_dir,
        "PIPEWIRE_DEBUG": "2,default:3",
    }

    san_log = env.path("san")
    env.start("daemon", [binary, "-c", conf], env={
        **common_env,
        "ASAN_OPTIONS": f"log_path={san_log}:detect_leaks=1:halt_on_error=0",
        "UBSAN_OPTIONS": f"log_path={san_log}:print_stacktrace=1:halt_on_error=0",
    })
    env.start("player", [
        sys.executable, "-I", os.path.join(HERE, "mock_player.py"),
        "--work-dir", env.dir, "--control", env.path("player.ctl"),
        "--calls", env.path("player-calls.jsonl"),
    ])

    # 1. Discovery: 2 standalone speakers + 1 stereo pair + 1 all-speakers sink = 4 sinks
    nodes = wait_for(lambda: len(pw_nodes()) == 4 and pw_nodes(), 8)
    check("sinks created for standalone speakers, stereo pair, and all speakers",
          bool(nodes) and len(nodes) == 4,
          ", ".join(sorted(nodes)) if nodes else "none")
    if not nodes:
        return
    a_id, a_info = nodes["airplay2_sink.testa"]

    # 2. ProcessLatency reported to PipeWire
    expected_ms = int(subprocess.run(
        [binary, "-c", conf, "--print-latency"], capture_output=True, text=True, check=True
    ).stdout)
    lat = [p for p in (a_info.get("params") or {}).get("ProcessLatency", [])]
    ns = lat[0].get("ns") if lat else None
    check(f"process latency reported ({expected_ms} ms)",
          expected_ms == 2142 and ns == expected_ms * 1000000,
          f"{ns} ns, expected {expected_ms} ms")

    # 3. Pre-seeded speaker volume mirrored on sink (40% -> 0.40)
    vol = wait_for(lambda: (v := sink_volume(a_id)) is not None and abs(v - 0.40) < 0.011 and v, 5)
    check("saved speaker volume mirrored on sink", bool(vol), f"{sink_volume(a_id)}")

    # 4. Playback to Test A: 48 kHz / 24-bit S32_LE constant-rate pacing
    play_to(env, "airplay2_sink.testa")
    sess = wait_for(lambda: (s := latest_session(env, "Test A")) and s["status"] == "play" and s, 5)
    check("cliairplay spawned in 48 kHz / 24-bit shared-PTP mode",
          bool(sess) and sess["samplerate"] == 48000 and sess["bitdepth"] == 24
          and "--ptp-shared" in sess["flags"],
          f"sr={sess['samplerate']} bd={sess['bitdepth']}" if sess else "no session")
    if not sess:
        return

    time.sleep(1.0)
    s0 = latest_session(env, "Test A")
    time.sleep(5.0)
    s1 = latest_session(env, "Test A")
    rate = (s1["audio_bytes"] - s0["audio_bytes"]) / (s1["samples"][-1][0] - s0["samples"][0][0]
                                                       if s0["samples"] == s1["samples"]
                                                       else s1["samples"][-1][0] - s0["samples"][-1][0])
    check("audio paced at 48000 Hz / S32_LE (384000 B/s)",
          abs(rate - RATE_BYTES) / RATE_BYTES < 0.008, f"{rate:.0f} B/s")
    check("non-zero 24-bit audio reaches cliairplay stdin",
          s1["audio_nonzero"] > RATE_BYTES // 2, f"{s1['audio_nonzero']} non-zero bytes")

    samples = s1["samples"]
    gaps = [b[0] - a[0] for a, b in zip(samples, samples[1:]) if b[0] - a[0] > 0]
    check("no stall in realtime audio feed", bool(gaps) and max(gaps) < 0.1,
          f"max gap {max(gaps) * 1000:.0f} ms" if gaps else "no samples")

    # 5. Now Playing metadata + valid JPEG artwork + single-batch track change
    md_ok = wait_for(lambda: (s := latest_session(env, "Test A")) and len(s["metadata"]) >= 1 and s["metadata"], 5)
    check("now playing metadata + artwork delivered",
          bool(md_ok) and md_ok[-1]["title"] == "Test title"
          and md_ok[-1]["artist"] == "Test artist"
          and md_ok[-1]["artwork_valid"] and md_ok[-1]["artwork_bytes"] > 2000,
          str(md_ok[-1]) if md_ok else "no metadata")

    n_meta_before = len(latest_session(env, "Test A")["metadata"])
    player(env, "track Second title")
    wait_for(lambda: any(m["title"] == "Second title" for m in latest_session(env, "Test A")["metadata"]), 5)
    time.sleep(0.4)
    n_meta_after = len(latest_session(env, "Test A")["metadata"])
    check("track change sent in one SENDMETA batch",
          n_meta_after - n_meta_before == 1, f"{n_meta_after - n_meta_before} SENDMETA call(s)")

    # 6. Sink volume -> speaker cmdpipe VOLUME=70, and DACP reverse volume -> sink slider + 403 auth check
    subprocess.run(["wpctl", "set-volume", str(a_id), "0.70"], check=True)
    vol_sent = wait_for(lambda: 70 in (latest_session(env, "Test A") or {}).get("volumes", []), 5)
    check("sink volume sent to cliairplay cmdpipe", bool(vol_sent))

    check("unauthenticated DACP request refused (403)", dacp_get("/ctrl-int/1/playpause") == 403)
    check("forged Active-Remote DACP request refused (403)", dacp_get("/ctrl-int/1/playpause", token=999) == 403)

    ar_token = latest_session(env, "Test A")["active_remote"]
    code_204 = dacp_get("/ctrl-int/1/setproperty?dmcp.device-volume=-15.0", token=ar_token)
    mirrored = wait_for(lambda: (v := sink_volume(a_id)) is not None and abs(v - 0.50) < 0.015 and v, 5)
    check("speaker DACP hardware volume callback mirrored on sink (50%)",
          code_204 == 204 and bool(mirrored), f"HTTP {code_204}, wpctl={sink_volume(a_id)}")

    # 7. Remote commands from cliairplay stdout -> MPRIS, plus app pause/resume splice
    cur_pid = latest_session(env, "Test A")["pid"]
    for cmd, method in (("next", "Next"), ("prev", "Previous"), ("playpause", "PlayPause")):
        inject_stdout(env, f"[EVENT] remote command={cmd}", pid=cur_pid)
        ok = wait_for(lambda: method in player_calls(env), 3)
        check(f"remote '{cmd}' -> MPRIS {method}", bool(ok))

    paused = wait_for(lambda: (latest_session(env, "Test A") or {}).get("pauses", 0) >= 1, 5)
    check("application pause sends ACTION=PAUSE", bool(paused))
    inject_stdout(env, "[EVENT] remote command=playpause", pid=cur_pid)
    resumed = wait_for(
        lambda: (s := latest_session(env, "Test A")) and s["flushes"] >= 1 and len(s["starts"]) >= 2,
        5,
    )
    check("application resume flushes and re-anchors playback", bool(resumed))

    # 8. Oversized/malformed MPRIS metadata survival
    player(env, "huge")
    time.sleep(1.0)
    check("survives oversized/malformed MPRIS metadata", env.procs["daemon"].poll() is None)
    player(env, "track Normal again")

    # 9. Switching sinks (Test A -> Test B) tears down Test A and spawns Test B
    player(env, "stop")
    time.sleep(0.4)
    play_to(env, "airplay2_sink.testb")
    sw = wait_for(lambda: (s := latest_session(env, "Test B")) and s["status"] == "play" and s, 5)
    old_a_exited = wait_for(lambda: latest_session(env, "Test A", active_only=False)["exited"], 3)
    check("switching sinks tears down previous session and starts new speaker",
          bool(sw) and bool(old_a_exited))

    # 10. Idle release after idle_timeout (3 s)
    b_pid = sw["pid"]
    player(env, "stop")
    released = wait_for(
        lambda: any(s["pid"] == b_pid and s["exited"] for s in mock_sessions(env, "Test B")),
        7,
    )
    check("speakers released after idle_timeout", bool(released))

    # 10b. Slow speaker connect (550 ms > old 171 ms 64 KiB pipe):
    # verify zero stdin bytes during connect and exact 100 ms live-trim at START
    with open(os.path.join(env.mock_dir, "connect_delay_ms"), "w") as df:
        df.write("550\n")
    prev_b_pids = {s["pid"] for s in mock_sessions(env, "Test B")}
    play_to(env, "airplay2_sink.testb")
    slow_b = wait_for(
        lambda: next((s for s in mock_sessions(env, "Test B", active_only=True)
                      if s["pid"] not in prev_b_pids and s["status"] == "play"), None),
        6,
    )
    os.unlink(os.path.join(env.mock_dir, "connect_delay_ms"))
    time.sleep(0.25)
    slow_b = next((s for s in mock_sessions(env, "Test B", active_only=False)
                   if slow_b and s["pid"] == slow_b["pid"]), slow_b)
    # 100 ms live-trim (38400 B) + ~250 ms streaming (~96000 B) = ~134400 B;
    # without live-trim it would include the 550 ms connect backlog (~307200 B).
    lead_delta = (slow_b["start_unix_ms"] - slow_b["start_wall_unix_ms"]) if (slow_b and slow_b["start_wall_unix_ms"]) else -1
    check("live-trim discards 550 ms connect backlog down to 100 ms pipe_start_buffer_ms and anchors START_UNIX_MS at +2000 ms",
          bool(slow_b)
          and slow_b["audio_bytes_at_connect"] == 0
          and 80000 <= slow_b["audio_bytes"] <= 200000
          and 1940 <= lead_delta <= 2060,
          f"at_connect={slow_b['audio_bytes_at_connect']}B total_after_250ms={slow_b['audio_bytes']}B lead={lead_delta}ms"
          if slow_b else "no session")
    player(env, "stop")
    wait_for(lambda: not mock_sessions(env, active_only=True), 7)

    # 11. Stereo pair (PodLeft + PodRight): shared START_UNIX_MS + discrete (L, L) / (R, R) split
    left_wav = env.path("left-only.wav")
    make_left_only_wav(left_wav, seconds=3)
    pw_play = subprocess.Popen(["pw-play", "--target", "airplay2_sink.pair-pairuuid1", left_wav])
    pair_ok = wait_for(
        lambda: (l := latest_session(env, "PodLeft")) and (r := latest_session(env, "PodRight"))
        and l["status"] == "play" and r["status"] == "play" and (l, r),
        5,
    )
    pw_play.wait(timeout=10)
    l_sess = latest_session(env, "PodLeft", active_only=False)
    r_sess = latest_session(env, "PodRight", active_only=False)
    check("stereo pair spawns both PodLeft and PodRight with identical START_UNIX_MS",
          bool(pair_ok) and l_sess["start_unix_ms"] == r_sess["start_unix_ms"],
          f"L={l_sess['start_unix_ms'] if l_sess else None} R={r_sess['start_unix_ms'] if r_sess else None}")
    check("stereo pair routes Left-only signal exclusively to PodLeft (L,L) and silence to PodRight (R,R)",
          bool(l_sess and r_sess)
          and l_sess["left_abs_sum"] > 100000
          and abs(l_sess["left_abs_sum"] - l_sess["right_abs_sum"]) == 0
          and r_sess["left_abs_sum"] < 1000 and r_sess["right_abs_sum"] < 1000,
          f"PodLeft=({l_sess['left_abs_sum']},{l_sess['right_abs_sum']}) "
          f"PodRight=({r_sess['left_abs_sum']},{r_sess['right_abs_sum']})" if (l_sess and r_sess) else "none")

    wait_for(lambda: not mock_sessions(env, active_only=True), 7)

    # 12. Child crash survival
    prev_a_pids = {s["pid"] for s in mock_sessions(env, "Test A")}
    play_to(env, "airplay2_sink.testa")
    crashed_target = wait_for(
        lambda: next((s for s in mock_sessions(env, "Test A", active_only=True)
                      if s["pid"] not in prev_a_pids), None),
        5,
    )
    if crashed_target:
        try:
            os.kill(crashed_target["pid"], signal.SIGKILL)
        except ProcessLookupError:
            pass
    player(env, "stop")
    time.sleep(1.0)
    check("survives unexpected cliairplay child exit",
          bool(crashed_target) and env.procs["daemon"].poll() is None)

    # Wait past RETRY_DELAY_NS (5s) before endurance cycles
    time.sleep(5.2)

    # 13. Endurance: claim/release cycles must not leak descriptors
    def cycles(n):
        for i in range(n):
            play_to(env, "airplay2_sink.testa" if i % 2 else "airplay2_sink.testb")
            time.sleep(0.9)
            player(env, "stop")
            time.sleep(3.4)
        wait_for(lambda: not mock_sessions(env, active_only=True), 5)

    cycles(2)
    _, fds0 = daemon_resources(env)
    cycles(args.cycles)
    _, fds1 = daemon_resources(env)
    grown = sorted(set(fds1.values()) - set(fds0.values()))
    check(f"no fd leak over {args.cycles} play/release cycles", len(fds1) <= len(fds0),
          f"{len(fds0)} -> {len(fds1)}" + (f", new: {grown}" if grown else ""))

    # 14. Clean shutdown + sanitizer verdict
    code = env.stop("daemon")
    check("clean shutdown", code == 0, f"exit {code}")
    time.sleep(0.4)
    reports = []
    for path in glob.glob(san_log + "*"):
        with open(path) as f:
            txt = f.read().strip()
            if txt:
                reports.append(txt)
    check("no AddressSanitizer/LeakSanitizer/UBSan reports", not reports,
          f"{len(reports)} report(s), see {san_log}.*" if reports else "")
    if reports:
        args.keep = True
        print(reports[0][:3000])

    # 15. Memory stability with non-sanitized build
    plain = env.build(sanitize=False)
    env.start("plain", [plain, "-c", conf], env=common_env)
    wait_for(lambda: len(pw_nodes()) == 4, 8)
    cycles(2)
    rss0, _ = daemon_resources(env, "plain")
    cycles(args.cycles)
    rss1, _ = daemon_resources(env, "plain")
    check(f"memory stable over {args.cycles} cycles", rss1 - rss0 < 512, f"{rss0} -> {rss1} KiB")
    env.stop("plain")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--cycles", type=int, default=12, help="play/stop cycles for the endurance test")
    args = parser.parse_args()

    env = Env(args)
    try:
        run(env, args)
    finally:
        env.cleanup()

    failed = [r for r in results if not r[1]]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
