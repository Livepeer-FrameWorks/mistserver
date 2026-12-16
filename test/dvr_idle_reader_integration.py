#!/usr/bin/env python3
"""A reader that reaches a growing DVR while its input stops for inactivity is served.

A rolling DVR is an EVENT HLS playlist (no ENDLIST yet) that MistInHLS serves from its own pages.
With a short input timeout, the input stops a moment after its last reader left. A reader that
arrives while that input stops must be served, by the input it joined or by the next one, never
refused with "Could not connect to stream" or cut short.

The input asks STREAM_UNLOAD before it stops. Its handler sends the next reader at an offset to
its answer that sweeps from well before to just after the input proceeds to stop. Each reader
boots the next input when it arrives after the stop, so every round ends in another stop.
"""
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, fixture_inputs

SEGMENT = 1
SEGMENTS = 120
INPUT_TIMEOUT = 2
# Reader offsets to the STREAM_UNLOAD answer, in seconds: negative ones arrive before it.
OFFSETS = [round(-0.08 + 0.0025 * step, 4) for step in range(41)]
CUT_SECONDS = 2
CLOSE_LINE = 'Input closing cleanly with reason: no activity for'


def run(*args, **kwargs):
    return subprocess.run(list(args), check=True, timeout=120, **kwargs)


def fetch(url):
    """Returns (status, body length)."""
    try:
        with urllib.request.urlopen(url, timeout=30) as response:
            return response.status, len(response.read())
    except urllib.error.HTTPError as error:
        print("DVR request refused:", error.code, error.read(256), file=sys.stderr, flush=True)
        return error.code, 0
    except OSError as error:
        return repr(error), 0


def input_running(env):
    """Whether an HLS input of this fixture still runs. The stream stays in active_streams until
    its viewers' sessions expire, which takes far longer than the input takes to stop."""
    for pid in fixture_inputs(env):
        try:
            state = Path('/proc/%d/stat' % pid).read_text().rsplit(')', 1)[1].split()[0]
            if state != 'Z' and Path('/proc/%d/comm' % pid).read_text().strip() == 'MistInHLS':
                return True
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
    return False


def main():
    if os.environ.get('MIST_RUN_MEDIA_TESTS') != '1':
        return 77
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    f = Fixture(build / 'MistController', ffmpeg)
    f.env['UDP_API'] = 'udp://127.0.0.1:0'
    success = False
    server = None
    try:
        total = SEGMENT * SEGMENTS
        source = f.root / 'source.ts'
        run(ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10:duration=%d' % total,
            '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=%d' % total,
            '-c:v', 'libx264', '-threads', '1', '-preset', 'ultrafast', '-g', '10', '-keyint_min', '10',
            '-sc_threshold', '0', '-bf', '0', '-c:a', 'aac', '-f', 'mpegts', str(source), env=f.tool_env)
        segments = f.root / 'segments'
        segments.mkdir()
        run(ffmpeg, '-v', 'error', '-y', '-i', str(source), '-c', 'copy', '-f', 'segment',
            '-segment_time', str(SEGMENT), '-segment_format', 'mpegts', str(segments / 'seg%d.ts'), env=f.tool_env)
        # The playlist a recording keeps appending to: EVENT, without ENDLIST.
        begin = time.time() - total - 5
        lines = ['#EXTM3U', '#EXT-X-VERSION:3', '#EXT-X-PLAYLIST-TYPE:EVENT',
                 '#EXT-X-TARGETDURATION:%d' % (SEGMENT + 1), '#EXT-X-MEDIA-SEQUENCE:0']
        for index in range(SEGMENTS):
            stamp = datetime.fromtimestamp(begin + index * SEGMENT, timezone.utc).isoformat(timespec='milliseconds')
            lines += ['#EXT-X-PROGRAM-DATE-TIME:' + stamp.replace('+00:00', 'Z'), '#EXTINF:%.3f,' % SEGMENT,
                      'segments/seg%d.ts' % index]
        (f.root / 'dvr.m3u8').write_text('\n'.join(lines) + '\n')
        dvr = 'dvr' + str(os.getpid())
        start = int(begin) + 10
        url_holder = {}

        # A whole cut of CUT_SECONDS at 10 fps and 48 kHz AAC is well above this many bytes.
        min_bytes = 4000
        results = []
        pending = []
        arrived = threading.Event()
        lock = threading.Lock()

        def read(offset):
            status, length = fetch(url_holder['url'])
            with lock:
                results.append((offset, status, length))
            arrived.set()

        class UnloadHandler(BaseHTTPRequestHandler):
            def do_POST(self):
                self.rfile.read(int(self.headers.get('Content-Length', 0)))
                with lock:
                    offset = pending.pop() if pending else None
                if offset is not None:
                    if offset < 0:
                        threading.Thread(target=read, args=(offset,), daemon=True).start()
                        time.sleep(-offset)
                    else:
                        def later():
                            time.sleep(offset)
                            read(offset)
                        threading.Thread(target=later, daemon=True).start()
                self.send_response(200)
                self.send_header('Content-Length', '4')
                self.end_headers()
                self.wfile.write(b'true')

            def log_message(self, *_):
                pass

        server = ThreadingHTTPServer(('127.0.0.1', 0), UnloadHandler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        streams = {dvr: {'source': str(f.root / 'dvr.m3u8'), 'inputtimeout': INPUT_TIMEOUT}}
        f.start(streams_override=streams, extra_protocols=[{'connector': 'EBML'}],
                triggers_override={'STREAM_UNLOAD': [{'handler': 'http://127.0.0.1:%d/' % server.server_port,
                                                      'sync': True, 'streams': [dvr], 'default': 'true'}]})
        f.streams.update(streams)
        log_path = f.root / 'mist.log'
        url_holder['url'] = 'http://127.0.0.1:%d/%s.mkv?startunix=%d&stopunix=%d&rate=0' % (
            f.http, dvr, start, start + CUT_SECONDS)

        for offset in OFFSETS:
            arrived.clear()
            with lock:
                pending[:] = [offset]
            # This reader boots the input, or keeps the one still running; the input then stops
            # for inactivity, and its STREAM_UNLOAD sends the reader of this round.
            status, length = fetch(url_holder['url'])
            assert status == 200 and length >= min_bytes, ('the DVR did not serve its first reader', offset, status, length)
            assert arrived.wait(INPUT_TIMEOUT + 15), ('the DVR input did not stop for inactivity', offset)
            # The next round starts once the input that stopped is gone and any input the reader
            # of this round booted stopped too: the boot reader of the next round must boot an input.
            closed = len(results)
            deadline = time.monotonic() + 2 * INPUT_TIMEOUT + 15
            while log_path.read_text(errors='replace').count(CLOSE_LINE) < closed or input_running(f.env):
                assert time.monotonic() < deadline, ('the DVR input did not stop after its round', offset)
                time.sleep(0.1)
            time.sleep(0.5)
        if os.environ.get('MIST_TEST_KEEP_LOG'):
            Path(os.environ['MIST_TEST_KEEP_LOG']).write_text((f.root / 'mist.log').read_text(errors='replace'))
        refused = [r for r in results if r[1] != 200 or r[2] < min_bytes]
        assert not refused, ('readers that arrived while the DVR input stopped were refused or cut short', refused)
        success = True
        print('PASS %d readers that arrived while the DVR input stopped were served' % len(results), flush=True)
        return 0
    finally:
        if server:
            server.shutdown()
        f.close(failed=not success)


if __name__ == '__main__':
    sys.exit(main())
