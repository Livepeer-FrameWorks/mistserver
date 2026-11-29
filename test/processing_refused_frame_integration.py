#!/usr/bin/env python3
"""A processing recording of a stream that misses a frame fails, with a reason that fits why.

The refusal is put on the stream state page as a writer does. RECORDING_END goes to an HTTP trigger
handler, so this checks the machine-readable reason that decides whether the job is tried again.
"""
import http.server
import mmap
import os
from pathlib import Path
import subprocess
import sys
import threading
from controller_capacity_lifecycle_integration import Fixture, until

REFUSED = 4  # STRMSTATE_FRAME_REFUSED_OFFSET
REASONS = {1: 'INTERNAL_ERROR', 2: 'SHM_LOST', 3: 'UNSUPPORTED', 4: 'OUT_OF_MEMORY', 5: 'OUT_OF_MEMORY'}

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


def mark(stream, reason):
    # Shared pages are files in the fixture's own directory where Mist is built without shared memory.
    name = 'MstSTATE' + stream
    page_file = next(iter(Path(f.env['TMP']).rglob(name)), Path('/dev/shm') / name)
    handle = os.open(page_file, os.O_RDWR)
    try:
        with mmap.mmap(handle, os.fstat(handle).st_size) as page:
            assert page[REFUSED] == 0, 'the stream already misses a frame'
            page[REFUSED] = reason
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
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=24', '-t', '6', '-c:v',
                    'libx264', '-preset', 'ultrafast', '-bf', '0', '-g', '24', '-pix_fmt', 'yuv420p', '-movflags',
                    '+faststart', str(source)], check=True, env=f.tool_env, timeout=60)
    streams = {reason: '%s%d' % (f.stream, reason) for reason in [0] + list(REASONS)}
    f.start(streams_override={name: {'source': str(source), 'process_controlled_realtime': True, 'realtime_speed': 1,
                                     'processes': []} for name in streams.values()},
            triggers_override={'RECORDING_END': [{'handler': 'http://127.0.0.1:%d/' % server.server_address[1],
                                                  'sync': False, 'streams': []}]})
    for reason, stream in streams.items():
        logs = [f.root / ('%s%d.log' % (kind, reason)) for kind in ('input', 'output')]
        with logs[0].open('wb') as log:
            feeder = subprocess.Popen([str(build / 'MistInMP4'), '-g', '4', '-r', '-s', stream, str(source)], env=f.env,
                                      stdout=log, stderr=subprocess.STDOUT)
            f.children.append(feeder)
        until(lambda: 'VoD metadata has' in logs[0].read_text(errors='replace'), 15, 'the input never started')
        recording = f.root / ('recording%d.mkv' % reason)
        with logs[1].open('wb') as log:
            output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', stream, str(recording) + '?video=all'], env=f.env,
                                      stdout=log, stderr=subprocess.STDOUT)
            f.children.append(output)
        until(lambda: recording.exists() and recording.stat().st_size, 15, 'the recording never started')
        if reason:
            mark(stream, reason)
        status = output.wait(timeout=30)
        until(lambda: any(payload[0] == stream for payload in ended), 10, 'RECORDING_END was not sent')
        payload = next(payload for payload in ended if payload[0] == stream)
        if not reason:
            assert status == 0 and any(line.startswith('CLEAN_') for line in payload), ('a complete recording', status, payload)
            continue
        assert status == 1 and REASONS[reason] in payload, (
            'refusal %d must end the recording as %s' % (reason, REASONS[reason]), status, payload)
        assert not recording.exists(), 'the incomplete recording was kept'
    success = True
    print('PASS every refusal fails its recording with its own reason', flush=True)
finally:
    if not success:
        for path in sorted(f.root.glob('output*.log')):
            print(path.name + '\n' + path.read_text(errors='replace')[-1200:], file=sys.stderr)
    f.close(failed=not success)
