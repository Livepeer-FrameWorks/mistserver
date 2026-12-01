#!/usr/bin/env python3
"""A viewer who starts a file whose index takes over a minute to build waits for the whole index.

A viewer who leaves while it is built stops waiting. Mode "seek": so does one who cancels a seek
to media that is not loaded yet."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import contextlib
import os
import re
import socket
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
seeking = len(sys.argv) > 3 and sys.argv[3] == 'seek'
BUILD_SECONDS, MEDIA_SECONDS = 75, 120

fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
server = None
try:
    source = fixture.root / 'source.mkv'
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'testsrc2=size=640x360:rate=25:duration=%d' % MEDIA_SECONDS, '-c:v', 'libx264', '-preset', 'ultrafast',
                    '-b:v', '2M', '-g', '50', '-bf', '0', '-pix_fmt', 'yuv420p', str(source)],
                   env=fixture.tool_env, check=True, timeout=90)
    media = source.read_bytes()
    rate = len(media) / BUILD_SECONDS
    full_speed, stalled = threading.Event(), threading.Event()
    if seeking:
        full_speed.set()

    class Slow(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *_):
            pass

        def reply(self, body):
            if not self.path.startswith('/source.mkv') or self.path.endswith('.dtsh'):
                self.send_response(404)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            begin, end, status = 0, len(media) - 1, 200
            wanted = re.match(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
            if wanted:
                begin, status = int(wanted.group(1)), 206
                end = min(int(wanted.group(2)), end) if wanted.group(2) else end
            self.send_response(status)
            self.send_header('Accept-Ranges', 'bytes')
            self.send_header('Content-Length', str(end + 1 - begin))
            if wanted:
                self.send_header('Content-Range', 'bytes %d-%d/%d' % (begin, end, len(media)))
            self.end_headers()
            if not body:
                return
            with contextlib.suppress(ConnectionError):
                while begin <= end:
                    while stalled.is_set():
                        time.sleep(0.1)
                    part = media[begin:min(begin + int(rate / 4), end + 1)]
                    self.wfile.write(part)
                    begin += len(part)
                    if not full_speed.is_set():
                        time.sleep(0.25)

        def do_GET(self):
            self.reply(True)

        def do_HEAD(self):
            self.reply(False)

        def do_PUT(self):
            self.rfile.read(int(self.headers.get('Content-Length', 0)))
            self.send_response(200)
            self.send_header('Content-Length', '0')
            self.end_headers()

    server = ThreadingHTTPServer(('127.0.0.1', 0), Slow)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = 'http://127.0.0.1:%d/source.mkv' % server.server_port
    played, left = 'played' + str(os.getpid()), 'left' + str(os.getpid())
    streams = {played: {'source': url}, left: {'source': url}}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    # The first viewer starts the input, and waits for all of the index it builds.
    started = time.monotonic()
    master = 'http://127.0.0.1:%d/hls/%s/index.m3u8' % (fixture.http, played)
    with urllib.request.urlopen(master, timeout=BUILD_SECONDS * 3) as response:
        status, playlist = response.status, response.read().decode(errors='replace')
    waited = time.monotonic() - started
    assert status == 200 and '#EXT-X-ERROR' not in playlist, ('the first viewer failed after %.1f s' % waited, playlist)
    assert seeking or waited > 60, ('the index was built too fast to prove the wait', waited)
    full_speed.set()
    variant = next(line for line in playlist.splitlines() if line and not line.startswith('#'))
    with urllib.request.urlopen(urllib.parse.urljoin(master, variant), timeout=30) as response:
        media_playlist = response.read().decode(errors='replace')
    covered = sum(float(v) for v in re.findall(r'#EXTINF:([\d.]+)', media_playlist))
    assert covered > MEDIA_SECONDS - 3, ('the playlist covers only part of the file', covered, media_playlist[:600])
    print('PASS the first viewer waited %.1f s and got %.1f s of %d s' % (waited, covered, MEDIA_SECONDS), flush=True)

    def outputs():
        """The HLS outputs. Their command lines do not name the stream, and this test does not run
        in parallel with others, so one that starts after a request belongs to that request."""
        listing = subprocess.run(['ps', '-axo', 'pid=,stat=,command='], capture_output=True, text=True, check=True).stdout
        return [line.split()[0] for line in listing.splitlines()
                if str(build / 'MistOutHLS') in line and not line.split()[1].startswith('Z')]

    def leaves(target, seconds, reason):
        """Requests target, leaves after the given time, and requires its output to exit."""
        before = set(outputs())
        client = socket.create_connection(('127.0.0.1', fixture.http), timeout=10)
        client.sendall(('GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n' % target).encode())
        until(lambda: set(outputs()) - before, 10, 'no output started for the viewer')
        waiting = set(outputs()) - before
        time.sleep(seconds)
        assert waiting & set(outputs()), 'the output did not wait for ' + reason
        client.close()
        closed = time.monotonic()
        until(lambda: not waiting & set(outputs()), 5,
              'the output kept running for a viewer who had left %s: %r' % (reason, waiting))
        print('PASS the output exited %.1f s after its viewer left %s' % (time.monotonic() - closed, reason), flush=True)

    if seeking:
        # The source stops answering, so the last segment's media cannot be loaded.
        last = [line for line in media_playlist.splitlines() if line and not line.startswith('#')][-1]
        target = urllib.parse.urlsplit(urllib.parse.urljoin(urllib.parse.urljoin(master, variant), last))
        stalled.set()
        leaves(target.path + ('?' + target.query if target.query else ''), 2, 'a seek')
    else:
        full_speed.clear()
        leaves('/hls/%s/index.m3u8' % left, 6, 'the index')
    success = True
finally:
    if server:
        stalled.clear()
        full_speed.set()
    fixture.close(failed=not success)
    if server:
        server.shutdown()
