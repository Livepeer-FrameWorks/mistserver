#!/usr/bin/env python3
"""A plain live recording of a stream that misses a frame fails, and keeps its file.

A writer that cannot store a frame records why and when on the stream state page; this test puts
that there as a writer does. A recording whose time holds the refused frame ends as failed with the
reason, so the hole is not silent; it records on and keeps its file, as its media cannot be recorded
again. A frame refused before the time a recording starts at leaves that recording complete.
"""
import http.server
import mmap
import os
from pathlib import Path
import struct
import subprocess
import sys
import threading
from controller_capacity_lifecycle_integration import Fixture, until

REFUSED = 4  # STRMSTATE_FRAME_REFUSED_OFFSET
REFUSED_SEC = 76  # STRMSTATE_FRAME_REFUSED_SEC_OFFSET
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


def mark(stream, second):
    """Records a frame refused at this media second, as a live writer does."""
    name = 'MstSTATE' + stream
    page_file = next(iter(Path(f.env['TMP']).rglob(name)), Path('/dev/shm') / name)
    handle = os.open(page_file, os.O_RDWR)
    try:
        with mmap.mmap(handle, os.fstat(handle).st_size) as page:
            page[REFUSED] = SHM_BUSY
            page[REFUSED_SEC:REFUSED_SEC + 4] = struct.pack('=I', second + 1)
    finally:
        os.close(handle)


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
            mark(stream, 1)
            options += '&recstart=6000'
        recording = f.root / ('recording-%s.mkv' % case)
        with logs[1].open('wb') as log:
            output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', stream, str(recording) + options], env=f.env,
                                      stdout=log, stderr=subprocess.STDOUT)
            f.children.append(output)
        until(lambda: recording.exists() and recording.stat().st_size, 15, 'the recording never started')
        if case == 'gap':
            # The recording starts at the oldest frame the stream holds, at 0 ms.
            mark(stream, 2)
        status = output.wait(timeout=30)
        until(lambda: any(payload[0] == stream for payload in ended), 10, 'RECORDING_END was not sent')
        payload = next(payload for payload in ended if payload[0] == stream)
        if case == 'gap':
            assert status == 1 and 'OUT_OF_MEMORY' in payload, ('a recording that misses a frame must fail', status, payload)
            assert recording.exists() and recording.stat().st_size, 'the live recording that misses a frame was removed'
            text = logs[1].read_text(errors='replace')
            assert 'missed a frame' in text, 'the recording did not log the frame it misses'
        else:
            assert status == 0 and any(line.startswith('CLEAN_') for line in payload), (
                'a complete recording (%s)' % case, status, payload)
        print('PASS', case, status, [line for line in payload if line.isupper()], flush=True)
    success = True
    print('PASS a plain live recording fails for a frame missing from its time, and keeps its file', flush=True)
finally:
    if not success:
        for path in sorted(f.root.glob('output*.log')):
            print(path.name + '\n' + path.read_text(errors='replace')[-1500:], file=sys.stderr)
    f.close(failed=not success)
