#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Mock cliairplay binary for pw-airplayd end-to-end tests.

Emulates cliairplay's CLI flags, stdin PCM stream consumption (measuring
byte rate, timing gaps, and Left/Right channel energy for S32_LE / S16_LE),
stdout [STATUS] / [EVENT] protocol, and --cmdpipe control loop without
opening any AirPlay network connections.
"""

import fcntl
import os
import signal
import struct
import sys
import threading
import time
import json


def parse_cli(argv):
    opts = {
        "flags": [],
        "host": None,
    }
    takes_val = {
        "--protocol", "--port", "--timing", "--dacp", "--activeremote",
        "--client-name", "--name", "--volume", "--samplerate", "--bitdepth",
        "--channels", "--debug", "--if", "--publish-ip", "--am", "--txt",
        "--auth", "--password", "--cmdpipe",
    }
    i = 1
    while i < len(argv):
        a = argv[i]
        if a in takes_val and i + 1 < len(argv):
            opts[a.lstrip("-")] = argv[i + 1]
            i += 2
        elif a.startswith("--"):
            opts["flags"].append(a)
            i += 1
        else:
            opts["host"] = a
            i += 1
    return opts


class MockSession:
    def __init__(self, opts):
        self.opts = opts
        self.pid = os.getpid()
        self.mock_dir = os.environ["PW_AIRPLAY_MOCK_DIR"]
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.bitdepth = int(opts.get("bitdepth", "24"))
        self.samplerate = int(opts.get("samplerate", "48000"))

        self.state = {
            "pid": self.pid,
            "name": opts.get("name", ""),
            "host": opts.get("host", ""),
            "port": int(opts.get("port", "7000")),
            "samplerate": self.samplerate,
            "bitdepth": self.bitdepth,
            "initial_volume": int(opts.get("volume", "35")),
            "volume": int(opts.get("volume", "35")),
            "volume_db": None,
            "active_remote": int(opts.get("activeremote", "0")),
            "dacp": opts.get("dacp", ""),
            "flags": opts["flags"],
            "status": "connected",
            "start_unix_ms": None,
            "starts": [],
            "flushes": 0,
            "pauses": 0,
            "disconnects": 0,
            "volumes": [],
            "metadata": [],
            "audio_bytes": 0,
            "audio_bytes_at_connect": 0,
            "audio_bytes_at_start": None,
            "start_wall_unix_ms": None,
            "audio_nonzero": 0,
            "left_abs_sum": 0,
            "right_abs_sum": 0,
            "samples": [],
            "eof": False,
            "exited": False,
        }
        self.pending = {}
        self.inject_cursor = 0
        self.save()

    def save(self):
        path = os.path.join(self.mock_dir, f"proc-{self.pid}.json")
        tmp = f"{path}.tmp"
        with self.lock:
            payload = json.dumps(self.state)
            with open(tmp, "w") as f:
                f.write(payload)
            os.replace(tmp, path)

    def emit(self, line):
        sys.stdout.write(line + "\n")
        sys.stdout.flush()

    def cmd_loop(self):
        cmdpipe = self.opts.get("cmdpipe")
        if not cmdpipe:
            return
        fd = -1
        try:
            fd = os.open(cmdpipe, os.O_RDONLY)
            buf = b""
            while not self.stop.is_set():
                chunk = os.read(fd, 4096)
                if not chunk:
                    time.sleep(0.02)
                    continue
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode("utf-8", errors="replace").rstrip("\r")
                    if line and "=" in line:
                        k, v = line.split("=", 1)
                        self.handle_kv(k, v)
        except OSError:
            pass
        finally:
            if fd >= 0:
                try:
                    os.close(fd)
                except OSError:
                    pass

    def handle_kv(self, k, v):
        if k == "VOLUME":
            val = int(float(v))
            with self.lock:
                self.state["volume"] = val
                self.state["volumes"].append(val)
            self.save()
        elif k == "VOLUME_DB":
            val = float(v)
            with self.lock:
                self.state["volume_db"] = val
            self.save()
        elif k in ("START_UNIX_MS", "TITLE", "ARTIST", "ALBUM", "DURATION", "PROGRESS", "ARTWORKFILE"):
            self.pending[k] = v
        elif k == "ACTION":
            if v == "START":
                req = int(self.pending.get("START_UNIX_MS", "0"))
                now_ms = int(time.time() * 1000)
                with self.lock:
                    self.state["start_unix_ms"] = req
                    self.state["start_wall_unix_ms"] = now_ms
                    self.state["audio_bytes_at_start"] = self.state["audio_bytes"]
                    self.state["starts"].append(req)
                    self.state["status"] = "play"
                self.save()
                self.emit(f"[STATUS] started requested_unix_ms={req} at_unix_ms={req}")
                self.emit("[STATUS] playing")
            elif v == "FLUSH":
                with self.lock:
                    self.state["flushes"] += 1
                self.save()
                self.emit("[STATUS] flushed")
            elif v == "PAUSE":
                with self.lock:
                    self.state["pauses"] += 1
                    self.state["status"] = "pause"
                self.save()
                self.emit("[STATUS] paused")
            elif v == "SENDMETA":
                art = self.pending.get("ARTWORKFILE", "")
                art_size = os.path.getsize(art) if art and os.path.exists(art) else 0
                art_head = b""
                if art_size >= 4:
                    with open(art, "rb") as af:
                        art_head = af.read(8)
                valid_img = art_head.startswith(b"\xff\xd8\xff") or art_head.startswith(b"\x89PNG\r\n\x1a\n")
                entry = {
                    "title": self.pending.get("TITLE"),
                    "artist": self.pending.get("ARTIST"),
                    "album": self.pending.get("ALBUM"),
                    "duration": int(self.pending.get("DURATION", "0")),
                    "progress": int(self.pending.get("PROGRESS", "0")),
                    "artwork_file": art,
                    "artwork_bytes": art_size,
                    "artwork_valid": valid_img,
                }
                with self.lock:
                    self.state["metadata"].append(entry)
                self.save()
            elif v == "DISCONNECT":
                with self.lock:
                    self.state["disconnects"] += 1
                    self.state["status"] = "stopped"
                self.save()
                self.stop.set()

    def inject_loop(self):
        inj_path = os.path.join(self.mock_dir, "inject.jsonl")
        while not self.stop.is_set():
            try:
                with open(inj_path, "r") as f:
                    lines = f.readlines()
                while self.inject_cursor < len(lines):
                    msg = json.loads(lines[self.inject_cursor])
                    self.inject_cursor += 1
                    target = msg.get("pid")
                    if target in (None, self.pid):
                        self.emit(msg["line"])
            except FileNotFoundError:
                pass
            except Exception:
                pass
            time.sleep(0.05)

    def run(self):
        signal.signal(signal.SIGTERM, lambda *_: self.stop.set())
        signal.signal(signal.SIGINT, lambda *_: self.stop.set())

        delay_path = os.path.join(self.mock_dir, "connect_delay_ms")
        if os.path.exists(delay_path):
            try:
                with open(delay_path) as df:
                    delay_ms = int(df.read().strip() or "0")
                if delay_ms > 0:
                    time.sleep(delay_ms / 1000.0)
            except Exception:
                pass

        # Verify stdin remained empty before ap2cl_connect() finishes
        fl = fcntl.fcntl(0, fcntl.F_GETFL)
        fcntl.fcntl(0, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        early = b""
        try:
            early = os.read(0, 65536)
        except BlockingIOError:
            early = b""
        fcntl.fcntl(0, fcntl.F_SETFL, fl)
        if early:
            with self.lock:
                self.state["audio_bytes"] += len(early)
                self.state["audio_bytes_at_connect"] = len(early)
            self.save()

        self.emit("[STATUS] connected")
        self.emit("[STATUS] clock_ready mode=ptp_shared state=ready")

        t_cmd = threading.Thread(target=self.cmd_loop, daemon=True)
        t_cmd.start()
        t_inj = threading.Thread(target=self.inject_loop, daemon=True)
        t_inj.start()

        frame_bytes = 8 if self.bitdepth > 16 else 4
        rem = b""
        last_save = time.monotonic()

        while not self.stop.is_set():
            try:
                chunk = os.read(0, 16384)
            except OSError:
                chunk = b""
            if not chunk:
                with self.lock:
                    self.state["eof"] = True
                break

            now = time.monotonic()
            nz = len(chunk) - chunk.count(0)
            buf = rem + chunk
            n_frames = len(buf) // frame_bytes
            used = n_frames * frame_bytes
            rem = buf[used:]

            l_sum = 0
            r_sum = 0
            if n_frames > 0:
                # Sample every 16th frame to keep CPU negligible under ASan tests
                step = 16 * frame_bytes
                if self.bitdepth > 16:
                    for off in range(0, used, step):
                        l_val, r_val = struct.unpack_from("<ii", buf, off)
                        l_sum += abs(l_val >> 8)
                        r_sum += abs(r_val >> 8)
                else:
                    for off in range(0, used, step):
                        l_val, r_val = struct.unpack_from("<hh", buf, off)
                        l_sum += abs(l_val)
                        r_sum += abs(r_val)

            with self.lock:
                self.state["audio_bytes"] += len(chunk)
                self.state["audio_nonzero"] += nz
                self.state["left_abs_sum"] += l_sum
                self.state["right_abs_sum"] += r_sum
                self.state["samples"].append([now, len(chunk)])
                if len(self.state["samples"]) > 4000:
                    self.state["samples"] = self.state["samples"][-2000:]

            if now - last_save >= 0.15:
                self.save()
                last_save = now

        with self.lock:
            self.state["exited"] = True
        self.save()


def main():
    opts = parse_cli(sys.argv)
    if "--check" in opts["flags"]:
        print("cliairplay v0.5.24-mock check")
        return 0
    MockSession(opts).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
