#!/usr/bin/env python3
"""A simulated live stream has one source while that source still builds its header.

A processing stream plays an HLS chapter as simulated live. Its input reads every segment to build
the header before it starts the buffer, and with a long chapter on a busy node that takes minutes.
A second request for the stream in that window (a viewer, a retried boot) must wait for that source
instead of starting another one: two sources feed the same buffer, and the second one's tracks are
added after a recording declared its header.

The chapter is what a DVR chapter finalize writes: transport stream segments with video and audio,
a recording gap where the encoder reconnected (new timestamps, a discontinuity, and a
PROGRAM-DATE-TIME that keeps the gap's wall-clock length). The first segment is held back by the
server, so the header build lasts until the test lets it go.
"""
import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

SEGMENT_SECONDS = 2
BEFORE_GAP = 4
AFTER_GAP = 4
GAP_MS = 24000
# The header build of the first source is held this long, within which a second source starts at once.
HOLD_SECONDS = 3
# 2026-12-09T21:13:18.228Z: a chapter finalized after its recording ended.
PROGRAM_START_MS = 1796850798228


def iso(ms):
    stamp = datetime.datetime.fromtimestamp(ms / 1000, datetime.timezone.utc)
    return stamp.strftime("%Y-%m-%dT%H:%M:%S.") + f"{ms % 1000:03d}Z"


def encode(ffmpeg, env, directory, prefix, count, ts_offset, frequency):
    directory.mkdir()
    subprocess.run([ffmpeg, "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25",
                    "-f", "lavfi", "-i", f"sine=frequency={frequency}:sample_rate=48000",
                    "-t", str(SEGMENT_SECONDS * count), "-c:v", "libx264", "-preset", "ultrafast",
                    "-g", str(25 * SEGMENT_SECONDS), "-keyint_min", str(25 * SEGMENT_SECONDS), "-sc_threshold", "0",
                    "-bf", "0", "-pix_fmt", "yuv420p", "-c:a", "aac", "-output_ts_offset", str(ts_offset),
                    "-f", "segment", "-segment_time", str(SEGMENT_SECONDS), "-segment_format", "mpegts",
                    str(directory / f"{prefix}%03d.ts")], env=env, check=True, timeout=60)
    files = sorted(directory.glob(f"{prefix}*.ts"))
    assert len(files) == count, (f"expected {count} segments", [f.name for f in files])
    return files


build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
fixture = Fixture(build / "MistController", ffmpeg)
fixture.env["UDP_API"] = "udp://127.0.0.1:0"
success = False
server = None
release = threading.Event()
first_segment_reads = []
lock = threading.Lock()
try:
    # Before the gap the DVR wrote timestamps from 5 s on; after the reconnect they restart near 1 s.
    files = encode(ffmpeg, fixture.tool_env, fixture.root / "before", "a", BEFORE_GAP, 5, 440)
    files += encode(ffmpeg, fixture.tool_env, fixture.root / "after", "b", AFTER_GAP, 1, 660)
    lines = ["#EXTM3U", "#EXT-X-VERSION:6", "#EXT-X-PLAYLIST-TYPE:VOD", f"#EXT-X-TARGETDURATION:{SEGMENT_SECONDS}",
             "#EXT-X-MEDIA-SEQUENCE:0"]
    for i, segment in enumerate(files):
        start_ms = PROGRAM_START_MS + i * SEGMENT_SECONDS * 1000
        if i >= BEFORE_GAP:
            start_ms += GAP_MS
        if i == BEFORE_GAP:
            lines.append("#EXT-X-DISCONTINUITY")
        lines += [f"#EXT-X-PROGRAM-DATE-TIME:{iso(start_ms)}", f"#EXTINF:{SEGMENT_SECONDS}.000,",
                  f"{segment.parent.name}/{segment.name}"]
    lines.append("#EXT-X-ENDLIST")
    playlist = ("\n".join(lines) + "\n").encode()

    class Chapter(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def reply(self, send):
            name = self.path.split("?")[0].lstrip("/")
            if name == "chapter.m3u8":
                body = playlist
            elif (fixture.root / name).is_file():
                body = (fixture.root / name).read_bytes()
            else:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if not send:
                return
            if name == f"{files[0].parent.name}/{files[0].name}":
                with lock:
                    first_segment_reads.append(time.monotonic())
                # Held for less than the input's 5 s read timeout, so the header read gets it at once.
                release.wait(HOLD_SECONDS + 1)
            self.wfile.write(body)

        def do_GET(self):
            self.reply(True)

        def do_HEAD(self):
            self.reply(False)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Chapter)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()

    stream = "processing+single" + str(os.getpid())
    # The processing stream settings FrameWorks configures for its processing+ streams.
    streams = {"processing": {"name": "processing", "source": f"http://127.0.0.1:{server.server_port}/chapter.m3u8",
                              "realtime": True, "process_controlled_realtime": True}}
    fixture.start(streams_override=streams)
    fixture.streams.add(stream)

    def sources():
        # An input runs as a supervising process and the child it restarts: count the supervisors.
        listing = subprocess.run(["ps", "-axo", "pid=,ppid=,stat=,command="], capture_output=True, text=True,
                                 check=True).stdout
        hls = {}
        for line in listing.splitlines():
            pid, ppid, stat, command = line.split(None, 3)
            if "MistInHLS" in command and stream in command and not stat.startswith("Z"):
                hls[pid] = ppid
        return {pid for pid, ppid in hls.items() if ppid not in hls}

    def boot():
        # Helmsman boots a processing stream with a stream info request, as a viewer would.
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{fixture.http}/json_{stream}.js", timeout=90) as response:
                response.read()
        except OSError:
            pass

    boots = [threading.Thread(target=boot, daemon=True)]
    boots[0].start()
    until(lambda: first_segment_reads, 30, "the input never started reading the chapter for its header")
    # Helmsman boots again when the stream is not up after its retry interval.
    boots.append(threading.Thread(target=boot, daemon=True))
    boots[1].start()
    # A second source reads the same first segment for its own header; give it the time to show up.
    deadline = first_segment_reads[0] + HOLD_SECONDS
    while time.monotonic() < deadline and len(sources()) < 2:
        time.sleep(0.1)
    running = sources()
    release.set()
    assert len(running) == 1, (f"a second request started another source of the stream while the first built its "
                               f"header: {len(running)} MistInHLS sources (PIDs {sorted(running)})")

    # Once the stream is up, the chapter finalize pushes it to its recording.
    for thread in boots:
        thread.join(90)
    recording = fixture.root / "recording.mkv"
    output_log = (fixture.root / "output.log").open("wb")
    recorder = subprocess.Popen([build / "MistOutEBML", "--debug", "4", "-s", stream,
                                 f"{recording}?video=all&audio=all&subtitle=none&meta=none"],
                                env=fixture.env, stdout=output_log, stderr=subprocess.STDOUT)
    fixture.children.append(recorder)
    returncode = recorder.wait(timeout=120)
    output_log.close()
    output = (fixture.root / "output.log").read_text(errors="replace")
    reasons = [line for line in output.splitlines() if "FAIL" in line or "exit reason" in line]
    assert returncode == 0 and "not declared in the recording header" not in output, (
        "the recording of the chapter did not finish cleanly", returncode, reasons[-4:])
    probe = json.loads(subprocess.run([ffprobe, "-v", "error", "-show_entries", "stream=codec_type:packet=pts_time",
                                       "-of", "json", str(recording)], env=fixture.tool_env, check=True,
                                      capture_output=True, timeout=30).stdout)
    kinds = sorted(s["codec_type"] for s in probe["streams"])
    assert kinds == ["audio", "video"], f"the recording holds {kinds}, not the chapter's one video and one audio track"
    times = [float(p["pts_time"]) for p in probe["packets"] if "pts_time" in p]
    media_s = (BEFORE_GAP + AFTER_GAP) * SEGMENT_SECONDS
    duration = max(times) - min(times)
    assert media_s - 1.5 <= duration <= media_s + GAP_MS / 1000 + 1.5, (
        f"the recording spans {duration:.1f}s for {media_s}s of media around a {GAP_MS / 1000:.0f}s gap")
    success = True
    print("PASS a simulated live stream kept one source while it built its header, and its recording "
          "crossed the recording gap", flush=True)
finally:
    release.set()
    fixture.close(failed=not success)
    if server:
        server.shutdown()
