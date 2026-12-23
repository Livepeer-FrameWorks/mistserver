#!/usr/bin/env python3
"""A plain live recording of a stream that lost frames finishes and reports them.

A writer that cannot store a frame records why on the stream state page and adds it to the runs of
lost frames there; this test puts that there as a writer does. A recording whose time holds lost
frames records on, keeps its file and ends as it would without them, as ffmpeg and OBS do: its
RECORDING_END summary reports the frames, the milliseconds they span and their ranges, so the hole
is not silent. Frames lost before the time a recording starts at are not in its report.
"""
import http.server
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import sys
import threading
from controller_capacity_lifecycle_integration import Fixture, until

REFUSED = 4  # STRMSTATE_FRAME_REFUSED_OFFSET
GAPS = 368  # STRMSTATE_MEDIA_GAPS_OFFSET
GAP_SLOTS = 16  # STRMSTATE_MEDIA_GAPS_COUNT
SHM_BUSY = 4  # FRAME_REFUSED_SHM_BUSY

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
ended = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        ended.append(self.rfile.read(int(self.headers.get('Content-Length', 0))).decode(errors='replace').split('\n'))
        self.send_response(200)
        self.send_header('Content-Length', '4')
        self.end_headers()
        self.wfile.write(b'true')


def mark(stream, first_ms, last_ms, frames):
    """Records a run of frames refused from first_ms to last_ms, as a live writer does."""
    name = 'MstSTATE' + stream
    page_file = next(iter(Path(f.env['TMP']).rglob(name)), Path('/dev/shm') / name)
    handle = os.open(page_file, os.O_RDWR)
    try:
        with mmap.mmap(handle, os.fstat(handle).st_size) as page:
            page[REFUSED] = SHM_BUSY
            seq = struct.unpack('=I', page[GAPS:GAPS + 4])[0] + 1
            slot = GAPS + 8 + 24 * ((seq - 1) % GAP_SLOTS)
            page[slot:slot + 24] = struct.pack('=IIQQ', seq, frames, first_ms, last_ms)
            page[GAPS:GAPS + 4] = struct.pack('=I', seq)
    finally:
        os.close(handle)


def summary(payload):
    """The JSON track summary that ends a RECORDING_END payload."""
    return json.loads(next(line for line in reversed(payload) if line.startswith('{')))


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
server.daemon_threads = True
threading.Thread(target=server.serve_forever, daemon=True).start()
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
try:
    source = f.root / 'source.mp4'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=24', '-t', '12', '-c:v',
                    'libx264', '-preset', 'ultrafast', '-bf', '0', '-g', '24', '-pix_fmt', 'yuv420p', '-movflags',
                    '+faststart', str(source)], check=True, env=f.tool_env, timeout=60)
    cases = ['complete', 'gap', 'before']
    streams = {case: '%s%s' % (f.stream, case) for case in cases}
    f.start(streams_override={name: {'source': str(source)} for name in streams.values()},
            triggers_override={'RECORDING_END': [{'handler': 'http://127.0.0.1:%d/' % server.server_address[1],
                                                  'sync': False, 'streams': []}]})
    for case, stream in streams.items():
        logs = [f.root / ('%s-%s.log' % (kind, case)) for kind in ('input', 'output')]
        with logs[0].open('wb') as log:
            feeder = subprocess.Popen([str(build / 'MistInMP4'), '-g', '4', '-r', '-s', stream, str(source)], env=f.env,
                                      stdout=log, stderr=subprocess.STDOUT)
            f.children.append(feeder)
        until(lambda: 'VoD metadata has' in logs[0].read_text(errors='replace'), 15, 'the input never started')
        options = '?video=all'
        if case == 'before':
            # Refused in the first second of the stream; this recording starts at 6 seconds.
            mark(stream, 1000, 1100, 3)
            options += '&recstart=6000'
        recording = f.root / ('recording-%s.mkv' % case)
        with logs[1].open('wb') as log:
            output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', stream, str(recording) + options], env=f.env,
                                      stdout=log, stderr=subprocess.STDOUT)
            f.children.append(output)
        until(lambda: recording.exists() and recording.stat().st_size, 15, 'the recording never started')
        if case == 'gap':
            # The recording starts at the oldest frame the stream holds, at 0 ms.
            mark(stream, 2000, 2400, 10)
        # The recording ends once it played out the stream, which no producer writes to any more:
        # sooner than a reader's 25 s wait for data that does not come.
        status = output.wait(timeout=20)
        until(lambda: any(payload[0] == stream for payload in ended), 10, 'RECORDING_END was not sent')
        payload = next(payload for payload in ended if payload[0] == stream)
        assert status == 0 and any(line.startswith('CLEAN_') for line in payload), (
            'a live recording (%s) must finish normally' % case, status, payload)
        assert recording.exists() and recording.stat().st_size, 'the live recording (%s) was removed' % case
        gap = summary(payload).get('gap')
        if case == 'gap':
            assert gap == {'frames': 10, 'missing_ms': 400, 'ranges': [{'firstms': 2000, 'lastms': 2400, 'frames': 10}]}, (
                'the recording must report the frames it misses', gap)
            text = logs[1].read_text(errors='replace')
            assert 'lost 10 frames' in text, 'the recording did not log the frames it misses'
        else:
            assert gap is None, ('a recording (%s) without lost frames in its time reports a gap' % case, gap)
        print('PASS', case, status, [line for line in payload if line.isupper()], gap, flush=True)
    success = True
    print('PASS a plain live recording finishes and reports the frames missing from its time', flush=True)
finally:
    if not success:
        for path in sorted(f.root.glob('output*.log')):
            print(path.name + '\n' + path.read_text(errors='replace')[-1500:], file=sys.stderr)
    f.close(failed=not success)
