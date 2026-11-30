#!/usr/bin/env python3
"""What an input's source points at cannot make the input contact another local service.

The source itself may be local. Its redirects, segments, keys and init data may not lead to a
different host or port on this host or its private networks, and what a remote source points at
may not be a file of this host."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success, servers, contacted = False, [], []


class Quiet(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def answer(self, status, body=b'', **headers):
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, value)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def do_HEAD(self):
        self.do_GET()


class Other(Quiet):
    """Another local service. An input must not reach it."""

    def do_GET(self):
        contacted.append(self.path.split('?')[0].strip('/').split('.')[0])
        self.answer(404)


class Source(Quiet):
    def do_GET(self):
        name = self.path.split('?')[0].lstrip('/')
        if name in playlists:
            self.answer(200, playlists[name].encode())
        elif name in redirects:
            self.answer(302, Location=redirects[name])
        elif name.startswith('s') and (fixture.root / name).is_file():
            self.answer(200, (fixture.root / name).read_bytes())
        else:
            self.answer(404)


def serve(handler):
    server = ThreadingHTTPServer(('127.0.0.1', 0), handler)
    server.daemon_threads = True
    servers.append(server)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return 'http://127.0.0.1:%d/' % server.server_port


try:
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10:duration=6',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '20', '-bf', '0', '-pix_fmt', 'yuv420p', '-f', 'segment',
                    '-segment_time', '2', '-segment_format', 'mpegts', str(fixture.root / 's%d.ts')],
                   env=fixture.tool_env, check=True, timeout=30)
    for i in range(2):
        (fixture.root / ('s%d.ts' % i)).rename(fixture.root / ('private%d.ts' % i))
        (fixture.root / ('s%d.ts' % i)).write_bytes((fixture.root / ('private%d.ts' % i)).read_bytes())
    other, source = serve(Other), serve(Source)

    def playlist(*lines):
        return '\n'.join(('#EXTM3U', '#EXT-X-VERSION:7', '#EXT-X-TARGETDURATION:2', *lines, '#EXT-X-ENDLIST', ''))

    first, last = ('#EXTINF:2.0,', 's0.ts'), ('#EXTINF:2.0,', 's1.ts')
    playlists = {
        'plain.m3u8': playlist(*first, *last),
        'segment.m3u8': playlist(*first, '#EXTINF:2.0,', other + 'segment.ts'),
        'segmentredirect.m3u8': playlist(*first, '#EXTINF:2.0,', 'away.ts'),
        'key.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="%skey.bin"' % other, *first, *last),
        'file.m3u8': playlist('#EXTINF:2.0,', (fixture.root / 'private0.ts').as_uri(),
                              '#EXTINF:2.0,', (fixture.root / 'private1.ts').as_uri()),
        'map.m3u8': playlist('#EXT-X-MAP:URI="%smap.mp4"' % other, *first, *last),
    }
    redirects = {'redirect.m3u8': other + 'redirect.m3u8', 'away.ts': other + 'segmentredirect.ts'}
    cases = ['plain', 'redirect', 'segment', 'segmentredirect', 'key', 'map', 'file']
    names = {case: case + str(os.getpid()) for case in cases}
    streams = {names[case]: {'source': source + case + '.m3u8'} for case in cases}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    def status(case):
        try:
            with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, names[case]), timeout=25) as response:
                return json.load(response)
        except OSError:
            return {}

    until(lambda: '"video"' in json.dumps(status('plain').get('meta', {})), 30, 'a local source no longer plays')
    print('PASS a local source still plays', flush=True)
    reached = []
    for case in cases[1:]:
        if case == 'file':
            continue
        before = len(contacted)
        status(case)
        deadline = time.monotonic() + 6
        while time.monotonic() < deadline and len(contacted) == before:
            time.sleep(0.1)
        if len(contacted) > before:
            reached.append(case)
        print('%s %s' % ('REACHED' if case in reached else 'PASS', case), flush=True)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline and 'file' not in reached:
        if '"video"' in json.dumps(status('file').get('meta', {})):
            reached.append('file')
        time.sleep(0.5)
    print('%s file' % ('READ' if 'file' in reached else 'PASS'), flush=True)
    assert not reached, ('a source made its input contact another local service or read a local file through', reached)
    success = True
finally:
    fixture.close(failed=not success)
    for server in servers:
        server.shutdown()
