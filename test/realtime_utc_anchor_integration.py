#!/usr/bin/env python3
"""A simulated live stream of a source with a wall clock keeps that clock.

A processing stream plays its VoD source as simulated live. An HLS playlist with
EXT-X-PROGRAM-DATE-TIME gives the source a wall clock, so a recording of the stream must
carry the playlist's times as its Matroska DateUTC, and a unix-time cut of that recording
must find the media. A cut that starts before the recording starts at its first media.
"""
import datetime
import http.client
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from test_ports import free_port

# 2026-12-13T15:13:38.701Z: long before the test runs, as for a recording finalized later.
PROGRAM_START_MS = 1797174818701
SEGMENT_SECONDS = 2
SEGMENTS = 3


def run(command, **kwargs):
    return subprocess.run([str(v) for v in command], check=True, timeout=kwargs.pop("timeout", 60), **kwargs)


def wait_for(predicate, deadline=20):
    until = time.monotonic() + deadline
    while time.monotonic() < until:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError("timed out waiting for fixture readiness")


def iso(ms):
    stamp = datetime.datetime.fromtimestamp(ms / 1000, datetime.timezone.utc)
    return stamp.strftime("%Y-%m-%dT%H:%M:%S.") + f"{ms % 1000:03d}Z"


def cut(http_port, stream, start_unix, stop_unix):
    """Returns the status and body of a unix-time cut; a body shorter than its Content-Length fails."""
    query = urllib.parse.urlencode({"startunix": start_unix, "stopunix": stop_unix, "video": "source",
                                    "audio": "source", "subtitle": "none", "meta": "none"})
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{http_port}/{stream}.mkv?{query}", timeout=20) as response:
            try:
                return response.status, response.read()
            except http.client.IncompleteRead as err:
                raise AssertionError(f"cut body ended after {len(err.partial)} bytes, "
                                     f"short of its Content-Length {response.headers.get('Content-Length')}")
    except urllib.error.HTTPError as err:
        return err.code, err.read()


def media_seconds(ffprobe, path):
    probe = json.loads(run([ffprobe, "-v", "error", "-show_entries", "packet=pts_time,stream_index", "-of", "json", path],
                           stdout=subprocess.PIPE).stdout)
    times = [float(p["pts_time"]) for p in probe["packets"] if "pts_time" in p]
    return max(times) - min(times) if times else 0.0


def main():
    build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
    work = Path(tempfile.mkdtemp(prefix="mist-realtime-utc-"))
    env = dict(os.environ, TMP=str(work / "ipc"), MIST_CONTROL="1", PATH=str(build) + os.pathsep + os.environ["PATH"],
               UDP_API="udp://127.0.0.1:0")
    Path(env["TMP"]).mkdir()
    stream = "processing+utc" + str(os.getpid())
    vod = "utcvod" + str(os.getpid())
    controller = None
    success = False
    try:
        # Transport stream segments as a DVR writes them: timestamps that do not start at zero.
        segments = work / "segments"
        segments.mkdir()
        run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", f"testsrc2=size=320x240:rate=25",
             "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-t", SEGMENT_SECONDS * SEGMENTS,
             "-c:v", "libx264", "-preset", "ultrafast", "-g", 25 * SEGMENT_SECONDS, "-keyint_min", 25 * SEGMENT_SECONDS,
             "-sc_threshold", "0", "-c:a", "aac", "-output_ts_offset", "5000", "-f", "segment",
             "-segment_time", SEGMENT_SECONDS, "-segment_format", "mpegts", segments / "seg%03d.ts"])
        lines = ["#EXTM3U", "#EXT-X-VERSION:6", "#EXT-X-PLAYLIST-TYPE:VOD", f"#EXT-X-TARGETDURATION:{SEGMENT_SECONDS}",
                 "#EXT-X-MEDIA-SEQUENCE:0"]
        for i in range(SEGMENTS):
            lines += [f"#EXT-X-PROGRAM-DATE-TIME:{iso(PROGRAM_START_MS + i * SEGMENT_SECONDS * 1000)}",
                      f"#EXTINF:{SEGMENT_SECONDS}.000,", str(segments / f"seg{i:03d}.ts")]
        lines.append("#EXT-X-ENDLIST")
        playlist = work / "chapter.m3u8"
        playlist.write_text("\n".join(lines) + "\n")
        recording = work / "recording.mkv"

        api_port = free_port()
        http_port = free_port()
        config = {"account": {"test": {"password": "098f6bcd4621d373cade4e832627b4f6"}},
                  "config": {"debug": 4, "device_discovery": False,
                             "protocols": [{"connector": "HTTP", "interface": "127.0.0.1", "port": http_port},
                                           {"connector": "EBML"}],
                             "controller": {"interface": "127.0.0.1", "port": api_port, "username": None},
                             "sessionInputMode": 15, "sessionOutputMode": 15, "sessionStreamInfoMode": 1,
                             "sessionUnspecifiedMode": 0, "sessionViewerMode": 14, "tknMode": 15, "triggers": {}},
                  # The processing stream settings FrameWorks configures for its processing+ streams.
                  "streams": {"processing": {"name": "processing", "source": str(playlist), "realtime": True,
                                             "process_controlled_realtime": True},
                              vod: {"name": vod, "source": str(recording)}}}
        (work / "config.json").write_text(json.dumps(config))
        log = work / "controller.log"
        controller = subprocess.Popen([str(build / "MistController"), "-c", str(work / "config.json"), "-C", "r",
                                       "-L", str(log)], env=env)
        wait_for(lambda: log.exists() and "Controller started" in log.read_text(errors="replace"))

        # The recording boots the processing stream as a push would.
        with (work / "output.log").open("wb") as output_log:
            run([build / "MistOutEBML", "--debug", "4", "-s", stream,
                 str(recording) + "?video=all&audio=all&subtitle=all&meta=none"],
                env=env, stdout=output_log, stderr=subprocess.STDOUT, timeout=90)

        probe = json.loads(run([ffprobe, "-v", "error", "-show_entries", "format_tags=creation_time", "-of", "json",
                                recording], stdout=subprocess.PIPE).stdout)
        created = probe["format"]["tags"]["creation_time"]
        created_ms = int(datetime.datetime.fromisoformat(created.replace("Z", "+00:00")).timestamp() * 1000)
        assert abs(created_ms - PROGRAM_START_MS) < 1000, (
            f"recording DateUTC {created} is not the playlist's first PROGRAM-DATE-TIME {iso(PROGRAM_START_MS)}")

        start_s = PROGRAM_START_MS // 1000
        status, body = cut(http_port, vod, start_s + SEGMENT_SECONDS, start_s + 2 * SEGMENT_SECONDS)
        assert status == 200, f"cut inside the recording answered {status}: {body[:200]!r}"
        inside = work / "inside.mkv"
        inside.write_bytes(body)
        seconds = media_seconds(ffprobe, inside)
        assert 1.0 <= seconds <= SEGMENT_SECONDS + 2, f"cut of {SEGMENT_SECONDS}s inside the recording holds {seconds}s"
        status, body = cut(http_port, vod, start_s - 60, start_s + SEGMENT_SECONDS)
        assert status == 200, f"cut starting before the recording answered {status}: {body[:200]!r}"
        before = work / "before.mkv"
        before.write_bytes(body)
        seconds = media_seconds(ffprobe, before)
        assert 0.5 <= seconds <= SEGMENT_SECONDS + 2, f"cut starting before the recording holds {seconds}s"
        success = True
        print("PASS a simulated live recording keeps its source's wall clock for unix-time cuts", flush=True)
    finally:
        if controller:
            # Inputs detach from the controller and outlive it until their idle timeout, so stop
            # both streams' inputs (the cuts boot the VoD's) while the controller owns their IPC.
            for name in (stream, vod):
                subprocess.run([str(build / "MistUtilNuke"), name], env=env, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=10)
        if controller and controller.poll() is None:
            controller.send_signal(signal.SIGINT)
            try:
                controller.wait(timeout=10)
            except subprocess.TimeoutExpired:
                controller.kill()
                controller.wait()
        if success and os.environ.get("MIST_KEEP_TEST_ARTIFACTS") != "1":
            shutil.rmtree(work)
        else:
            print(f"Integration artifacts: {work}", file=sys.stderr, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
