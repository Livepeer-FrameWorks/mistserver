#!/usr/bin/env python3
"""A live HLS pull keeps running when one of its streams never gets a track.

H264 without parameter sets cannot be set up, so its packets have no track. The pull must skip them,
also when it later unloads old pages, and serve the audio it can set up."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import re
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
SEGMENT, WINDOW, SEGMENTS = 2, 4, 24

fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
server = None
try:
    media = fixture.root / 'hls'
    media.mkdir()
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'testsrc2=size=320x180:rate=10:duration=%d' % (SEGMENT * SEGMENTS), '-f', 'lavfi', '-i',
                    'sine=frequency=440:sample_rate=48000:duration=%d' % (SEGMENT * SEGMENTS), '-c:v', 'libx264', '-preset',
                    'ultrafast', '-g', str(10 * SEGMENT), '-bf', '0', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-f', 'segment',
                    '-segment_time', str(SEGMENT), '-segment_format', 'mpegts', str(media / 's%03d.ts')],
                   env=fixture.tool_env, check=True, timeout=60)
    files = sorted(media.glob('s*.ts'))
    # The muxer puts parameter sets into every segment: turn them into filler units, which are ignored.
    replaced = 0
    for segment in files:
        data, count = re.subn(b'\x00\x00\x01[\x67\x68\x27\x28]', b'\x00\x00\x01\x0c', segment.read_bytes())
        segment.write_bytes(data)
        replaced += count
    assert replaced >= 2 * len(files), ('segments kept their parameter sets', replaced)
    assert len(files) >= WINDOW + 4, ('too few segments', len(files))
    began = time.monotonic()

    class Live(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *_):
            pass

        def reply(self, send):
            name = self.path.split('?')[0].lstrip('/')
            if name == 'live.m3u8':
                last = min(len(files), WINDOW + int((time.monotonic() - began) / SEGMENT))
                first = last - WINDOW
                body = ('#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:%d\n' % (SEGMENT, first) +
                        ''.join('#EXTINF:%d.0,\n%s\n' % (SEGMENT, f.name) for f in files[first:last])).encode()
            elif (media / name).is_file():
                body = (media / name).read_bytes()
            else:
                self.send_response(404)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            if send:
                self.wfile.write(body)

        def do_GET(self):
            self.reply(True)

        def do_HEAD(self):
            self.reply(False)

    server = ThreadingHTTPServer(('127.0.0.1', 0), Live)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    stream = 'hlspull' + str(os.getpid())
    streams = {stream: {'source': 'http://127.0.0.1:%d/live.m3u8' % server.server_port, 'pagetimeout': 4, 'bufferTime': 4000}}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    def status():
        with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, stream), timeout=20) as response:
            return json.load(response)

    def inputs():
        listing = subprocess.run(['ps', '-axo', 'pid=,stat=,command='], capture_output=True, text=True, check=True).stdout
        return {line.split()[0] for line in listing.splitlines()
                if 'MistInHLS' in line and stream in line and not line.split()[1].startswith('Z')}

    until(lambda: 'audio' in json.dumps(status().get('meta', {}).get('tracks', {})), 40, 'the pull served no audio')
    tracks = json.dumps(status()['meta']['tracks'])
    assert '"video"' not in tracks, 'the video got a track, so this does not test a missing one: ' + tracks[:400]
    started = inputs()
    assert started, 'no pull input runs'
    # Several page unloads: the window slides by more than its own length.
    time.sleep(SEGMENT * (WINDOW + 4))
    log = (fixture.root / 'mist.log').read_text(errors='replace') + (fixture.root / 'controller.log').read_text(errors='replace')
    assert started <= inputs() and 'uncleanly shut down' not in log, (
        'the pull input crashed', sorted(started), sorted(inputs()), [l for l in log.splitlines() if 'uncleanly' in l][:2])
    assert 'audio' in json.dumps(status().get('meta', {}).get('tracks', {})), 'the pull stopped serving its audio'
    print('PASS a live HLS pull with a stream that gets no track kept running and served its audio', flush=True)
    success = True
finally:
    fixture.close(failed=not success)
    if server:
        server.shutdown()
