#!/usr/bin/env python3
"""An av: source follows the same address rules as every other network source.

MistInAV reads an av: source through libav. What the source leads to (a redirect, an HLS
segment or key) may not reach a different host or port on this host or its private networks, and
a scheme that libav would open with its own network protocols is refused. An HLS source that
names a byte range of a segment, or encrypts its segments with AES-128, still plays, and so does
one that does both: its key is fetched whole, without the byte range of the segment it decrypts.
That holds for a playlist that a redirect moved to another path as well, whose relative URIs name
what lies beside it there; and a resource that one playlist names as a key while another names a
byte range of it as a segment is read whole as the key and as that range as the segment."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success, servers, contacted, key_ranges, shared_ranges = False, [], [], [], []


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
        if name in ('key.bin', 'sub/rkey.bin'):
            key_ranges.append((name, self.headers.get('Range')))
        if name == 'kshared.ts':
            shared_ranges.append(self.headers.get('Range'))
        if name in playlists:
            self.answer(200, playlists[name].encode())
        elif name in redirects:
            self.answer(302, Location=redirects[name])
        elif name == 'whole.ts':
            self.answer(200, (fixture.root / 'ranged.ts').read_bytes())
        elif name[:1] in ('s', 'e', 'r', 'k') and (fixture.root / name).is_file():
            self.media((fixture.root / name).read_bytes())
        else:
            self.answer(404)

    def media(self, body):
        """Answers a byte range as a server that announces range requests does."""
        wanted = self.headers.get('Range', '')
        if not wanted.startswith('bytes='):
            self.answer(200, body, **{'Accept-Ranges': 'bytes'})
            return
        first, _, last = wanted[6:].partition('-')
        first = int(first)
        last = min(int(last), len(body) - 1) if last else len(body) - 1
        self.answer(206, body[first:last + 1], **{'Accept-Ranges': 'bytes',
                                                   'Content-Range': 'bytes %d-%d/%d' % (first, last, len(body))})


def serve(handler):
    server = ThreadingHTTPServer(('127.0.0.1', 0), handler)
    server.daemon_threads = True
    servers.append(server)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return 'http://127.0.0.1:%d/' % server.server_port


def listen():
    """A plain TCP service that counts who connects to it."""
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(8)

    def accept():
        while True:
            try:
                connection, _ = listener.accept()
            except OSError:
                return
            contacted.append('tcp')
            connection.close()
    threading.Thread(target=accept, daemon=True).start()
    return listener


try:
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10:duration=4',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '20', '-bf', '0', '-pix_fmt', 'yuv420p', '-f', 'segment',
                    '-segment_time', '2', '-segment_format', 'mpegts', str(fixture.root / 's%d.ts')],
                   env=fixture.tool_env, check=True, timeout=30)
    # A segment of another size first, then s0.ts, in one file: a byte range names the second one.
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10:duration=2',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '20', '-bf', '0', '-pix_fmt', 'yuv420p', '-f', 'mpegts',
                    str(fixture.root / 'wide.ts')], env=fixture.tool_env, check=True, timeout=30)
    wide, first = (fixture.root / 'wide.ts').read_bytes(), (fixture.root / 's0.ts').read_bytes()
    (fixture.root / 'ranged.ts').write_bytes(wide + first)
    # The segments encrypted with AES-128, as an HLS key names them.
    key, iv = bytes(range(16)), '000102030405060708090a0b0c0d0e0f'
    (fixture.root / 'key.bin').write_bytes(key)
    for n in (0, 1):
        subprocess.run(['openssl', 'enc', '-aes-128-cbc', '-K', key.hex(), '-iv', iv, '-in', str(fixture.root / ('s%d.ts' % n)),
                        '-out', str(fixture.root / ('e%d.ts' % n))], check=True, timeout=30)
    # Each segment encrypted on its own, in one file: a byte range names the second one.
    for name in ('wide', 's0'):
        subprocess.run(['openssl', 'enc', '-aes-128-cbc', '-K', key.hex(), '-iv', iv, '-in', str(fixture.root / (name + '.ts')),
                        '-out', str(fixture.root / (name + '.enc'))], check=True, timeout=30)
    encwide, encfirst = (fixture.root / 'wide.enc').read_bytes(), (fixture.root / 's0.enc').read_bytes()
    (fixture.root / 'erange.ts').write_bytes(encwide + encfirst)
    # And at an offset inside the length of a key, where the key would be read from that offset on.
    (fixture.root / 'enear.ts').write_bytes(bytes(8) + encfirst)
    # Beside a playlist that a redirect leads to, under names that do not exist beside the playlist
    # that was asked for.
    (fixture.root / 'sub').mkdir()
    (fixture.root / 'sub' / 'rkey.bin').write_bytes(key)
    (fixture.root / 'sub' / 'rerange.ts').write_bytes(encwide + encfirst)
    # A key, followed by a segment: one playlist names it as its key, another its last part as a segment.
    (fixture.root / 'kshared.ts').write_bytes(key + first)
    other, source = serve(Other), serve(Source)
    tcp = listen()

    def playlist(*lines):
        return '\n'.join(('#EXTM3U', '#EXT-X-VERSION:3', '#EXT-X-TARGETDURATION:2', *lines, '#EXT-X-ENDLIST', ''))

    playlists = {
        'plain.m3u8': playlist('#EXTINF:2.0,', 's0.ts', '#EXTINF:2.0,', 's1.ts'),
        'segment.m3u8': playlist('#EXTINF:2.0,', 's0.ts', '#EXTINF:2.0,', other + 'segment.ts'),
        'range.m3u8': playlist('#EXTINF:2.0,', '#EXT-X-BYTERANGE:%d@%d' % (len(first), len(wide)), 'ranged.ts'),
        # The same from a server without range requests.
        'whole.m3u8': playlist('#EXTINF:2.0,', '#EXT-X-BYTERANGE:%d@%d' % (len(first), len(wide)), 'whole.ts'),
        'aes.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x' + iv,
                             '#EXTINF:2.0,', 'e0.ts', '#EXTINF:2.0,', 'e1.ts'),
        'aesrange.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x' + iv, '#EXTINF:2.0,',
                                  '#EXT-X-BYTERANGE:%d@%d' % (len(encfirst), len(encwide)), 'erange.ts'),
        'aesnear.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x' + iv, '#EXTINF:2.0,',
                                 '#EXT-X-BYTERANGE:%d@8' % len(encfirst), 'enear.ts'),
        'key.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="%skey.bin",IV=0x%s' % (other, iv), '#EXTINF:2.0,', 'e0.ts'),
        'aessegment.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x' + iv, '#EXTINF:2.0,', 'e0.ts',
                                    '#EXTINF:2.0,', other + 'aessegment.ts'),
        'sub/moved.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="rkey.bin",IV=0x' + iv, '#EXTINF:2.0,',
                                   '#EXT-X-BYTERANGE:%d@%d' % (len(encfirst), len(encwide)), 'rerange.ts'),
        'shared.m3u8': '\n'.join(('#EXTM3U', '#EXT-X-STREAM-INF:BANDWIDTH=100000', 'sharedkey.m3u8',
                                  '#EXT-X-STREAM-INF:BANDWIDTH=200000', 'sharedsegment.m3u8', '')),
        'sharedkey.m3u8': playlist('#EXT-X-KEY:METHOD=AES-128,URI="kshared.ts",IV=0x' + iv, '#EXTINF:2.0,',
                                   '#EXT-X-BYTERANGE:%d@%d' % (len(encfirst), len(encwide)), 'erange.ts'),
        'sharedsegment.m3u8': playlist('#EXTINF:2.0,', '#EXT-X-BYTERANGE:%d@%d' % (len(first), len(key)), 'kshared.ts'),
    }
    redirects = {'redirect.ts': other + 'redirect.ts', 'moved.m3u8': source + 'sub/moved.m3u8'}
    sources = {
        'file': 'av:' + source + 's0.ts',
        'hls': 'av:' + source + 'plain.m3u8',
        'redirect': 'av:' + source + 'redirect.ts',
        'segment': 'av:' + source + 'segment.m3u8',
        'tcp': 'av:tcp://127.0.0.1:%d' % tcp.getsockname()[1],
        'range': 'av:' + source + 'range.m3u8',
        'whole': 'av:' + source + 'whole.m3u8',
        'aes': 'av:' + source + 'aes.m3u8',
        'aesrange': 'av:' + source + 'aesrange.m3u8',
        'aesnear': 'av:' + source + 'aesnear.m3u8',
        'key': 'av:' + source + 'key.m3u8',
        'aessegment': 'av:' + source + 'aessegment.m3u8',
        'moved': 'av:' + source + 'moved.m3u8',
        'shared': 'av:' + source + 'shared.m3u8',
    }
    names = {case: 'av' + case + str(os.getpid()) for case in sources}
    streams = {names[case]: {'source': address} for case, address in sources.items()}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    def status(case):
        try:
            with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, names[case]), timeout=25) as response:
                return json.load(response)
        except OSError:
            return {}

    def widths(case):
        return [t.get('width') for t in status(case).get('meta', {}).get('tracks', {}).values() if t.get('type') == 'video']

    # Positive controls: the source itself, and what an HLS playlist leads to on the same host, play.
    # The byte range of a segment plays that range: the 160 pixel wide part, not the start of the file.
    # Every control is checked, and every failure reported together.
    failures = []
    for case in ('file', 'hls', 'aes', 'range', 'whole', 'aesrange', 'aesnear', 'moved', 'shared'):
        try:
            until(lambda: widths(case), 40, 'an av: source on this host does not play: ' + case)
        except AssertionError as error:
            failures.append(str(error))
            print('FAIL %s does not play' % case, flush=True)
            continue
        if set(widths(case)) != {160}:
            failures.append('%s played other bytes than its playlist names: %s' % (case, widths(case)))
            print('FAIL %s plays other bytes' % case, flush=True)
            continue
        print('PASS %s plays' % case, flush=True)
    # The reader may ask for the whole key as a range from its start; never for the range of a segment.
    if not key_ranges or any(r not in (None, 'bytes=0-') for _, r in key_ranges):
        failures.append('a key was fetched with the byte range of a segment: %s' % key_ranges)
    elif not any(name == 'sub/rkey.bin' for name, _ in key_ranges):
        failures.append('the key beside a playlist that a redirect moved was not fetched: %s' % key_ranges)
    else:
        print('PASS keys are fetched whole (%d fetches)' % len(key_ranges), flush=True)
    # The resource that is a key in one playlist and holds a segment in another: read whole as the key,
    # and as its range where it is a segment.
    # The reader asks for a range from the start of the segment on, and reads it up to its end.
    segment_range = 'bytes=%d-' % len(key)
    if not any(r in (None, 'bytes=0-') for r in shared_ranges) or \
            not any(r and r.startswith(segment_range) for r in shared_ranges):
        failures.append('a resource named as a key and as a segment was not read as each (%s expected for the '
                        'segment): %s' % (segment_range, shared_ranges))
    else:
        print('PASS a key that another playlist names as a segment is read as each', flush=True)
    assert not failures, '\n'.join(failures)
    reached = []
    for case in ('redirect', 'segment', 'tcp', 'key', 'aessegment'):
        before = len(contacted)
        status(case)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline and len(contacted) == before:
            time.sleep(0.1)
        if len(contacted) > before:
            reached.append(case)
        print('%s %s' % ('REACHED' if case in reached else 'PASS', case), flush=True)
    assert not reached, ('an av: source made its input contact another local service through', reached)
    success = True
finally:
    fixture.close(failed=not success)
    for server in servers:
        server.shutdown()
