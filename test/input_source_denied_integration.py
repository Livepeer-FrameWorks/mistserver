#!/usr/bin/env python3
"""No input connects to an address that its stream's source_denied_cidrs lists.

Services on a denied address of this host count who contacts them. Each stream leads there in
another way: its source names the address, or a name of it, or an IPv6 form of it; or its source
is allowed and a redirect, a playlist, a segment, a key or an initialization section leads there.
An RTSP server that is allowed may not send the input's UDP packets there either. The same
sources reach those services without the option, and a relay between servers, which the token in
its source marks, does so with it."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until
from rtsp_udp_server import serve_udp_only

DENIED = '127.0.0.1'
build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]


def allowed_address():
    """Another address of this host, to serve sources that are allowed from."""
    for family, address in ((socket.AF_INET, '127.0.0.2'), (socket.AF_INET6, '::1')):
        try:
            with socket.socket(family, socket.SOCK_STREAM) as probe:
                probe.bind((address, 0))
            return family, address
        except OSError:
            continue
    print('SKIP this host has no second loopback address')
    sys.exit(77)


family, allowed = allowed_address()
allowed_host = '[%s]' % allowed if family == socket.AF_INET6 else allowed
fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success, closers, contacted, redirects, statuses = False, [], set(), {}, {}
asking, enough = [], threading.Event()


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


class Denied(Quiet):
    """The first part of the path is the stream that got here."""

    def do_GET(self):
        contacted.add(self.path.strip('/').split('/')[0])
        self.answer(404)


class Allowed(Quiet):
    def do_GET(self):
        name = self.path.lstrip('/')
        if name in redirects:
            self.answer(302, Location=redirects[name])
        elif (fixture.root / name).is_file():
            self.answer(200, (fixture.root / name).read_bytes())
        else:
            self.answer(404)


def serve(handler, address, server_family):
    class Server(ThreadingHTTPServer):
        address_family = server_family
        daemon_threads = True

        def handle_error(self, *_):
            """An input that stops closes its connections."""
    server = Server((address, 0), handler)
    closers.append(server.shutdown)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_port


def count(case, kind):
    """A service on the denied address that notes the first contact, for one stream."""
    service = socket.socket(socket.AF_INET, kind)
    service.bind((DENIED, 0))
    if kind == socket.SOCK_STREAM:
        service.listen(8)
    closers.append(service.close)

    def wait():
        try:
            if kind == socket.SOCK_STREAM:
                # Kept open, so that the input does not start over and over again.
                closers.append(service.accept()[0].close)
            else:
                service.recvfrom(2048)
            contacted.add(case)
        except OSError:
            pass
    threading.Thread(target=wait, daemon=True).start()
    return service.getsockname()[1]


def rtsp_over_udp(case):
    """An allowed RTSP server that only sends UDP and says that its base URL is on the denied address."""
    server, _ = serve_udp_only(family, allowed, 'rtsp://%s/a/' % DENIED, count(case, socket.SOCK_DGRAM))
    closers.append(server.close)
    return 'rtsp://%s:%d/a' % (allowed_host, server.getsockname()[1])


try:
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10:duration=2',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '20', '-bf', '0', '-pix_fmt', 'yuv420p', '-f', 'mpegts',
                    str(fixture.root / 's0.ts')], env=fixture.tool_env, check=True, timeout=30)
    port = serve(Denied, DENIED, socket.AF_INET)
    base = 'http://%s:%d/' % (allowed_host, serve(Allowed, allowed, family))

    def playlist(*lines):
        return '\n'.join(('#EXTM3U', '#EXT-X-VERSION:7', '#EXT-X-TARGETDURATION:2', *lines, '#EXT-X-ENDLIST', ''))

    def denied_url(case, name):
        return 'http://%s:%d/%s/%s' % (DENIED, port, case, name)

    segment = ('#EXTINF:2.0,', base + 's0.ts')
    # A playlist on this host's disk may lead to every address, so only the list stops these.
    local = {
        'segment': playlist(*segment, '#EXTINF:2.0,', denied_url('segment', 's.ts')),
        'segmentredirect': playlist(*segment, '#EXTINF:2.0,', base + 'moved.ts'),
        'key': playlist('#EXT-X-KEY:METHOD=AES-128,URI="%s"' % denied_url('key', 'key.bin'), *segment),
        'map': playlist('#EXT-X-MAP:URI="%s"' % denied_url('map', 'map.mp4'), *segment),
        'child': '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=100000\n%s\n' % denied_url('child', 'child.m3u8'),
        'childredirect': '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=100000\n%smoved.m3u8\n' % base,
        'plain': playlist(*segment),
    }
    redirects['moved.ts'] = denied_url('segmentredirect', 's.ts')
    redirects['moved.m3u8'] = denied_url('childredirect', 'child.m3u8')
    sources = dict.fromkeys(local)
    sources.update({
        'address': denied_url('address', 'a.m3u8'),
        'name': 'http://localhost:%d/name/a.m3u8' % port,
        'mapped': 'http://[::ffff:%s]:%d/mapped/a.m3u8' % (DENIED, port),
        'forced': 'http-hls://%s:%d/forced/a' % (DENIED, port),
        'ts': denied_url('ts', 'a.ts'),
        'mkv': denied_url('mkv', 'a.mkv'),
        'rtsp': 'rtsp://%s:%d/a' % (DENIED, count('rtsp', socket.SOCK_STREAM)),
        'rtspudp': rtsp_over_udp('rtspudp'),
        'dtsc': 'dtsc://%s:%d/a?token=other.a' % (DENIED, count('dtsc', socket.SOCK_STREAM)),
    })
    if (build / 'MistInAV').exists():
        sources['av'] = 'av:' + denied_url('av', 'a.m3u8')
    if (build / 'MistInTSSRT').exists() or shutil.which('srt-live-transmit'):
        sources['srt'] = 'srt://%s:%d' % (DENIED, count('srt', socket.SOCK_DGRAM))
    if (build / 'MistInTSRIST').exists():
        sources['rist'] = 'rist://%s:%d' % (DENIED, count('rist', socket.SOCK_DGRAM))
    relay = 'dtsc://%s:%d/a?token=relay.a'
    lists = {'d': DENIED + '/32', 'n': '192.0.2.0/24', 'u': DENIED + ',localhost'}
    streams = {}

    def add(kind, case, source):
        """Adds a stream whose list denies the address (d), another one (n), or cannot be read (u)."""
        name = 'denied%s%s%d' % (kind, case, os.getpid())
        if case in local:
            # Each has a file of its own, because the header that an input saves beside it is reused.
            path = fixture.root / (name + '.m3u8')
            path.write_text(local[case])
            source = str(path)
        streams[name] = {'source': source, 'source_denied_cidrs': lists[kind], 'relay_token_prefix': 'relay.'}
        return name

    def run(names, wait):
        """Starts the streams, and gives them the time to connect."""
        def ask(name):
            deadline = time.monotonic() + wait
            while time.monotonic() < deadline and not enough.is_set() and '"video"' not in statuses.get(name, ''):
                try:
                    with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, name), timeout=wait) as response:
                        statuses[name] = response.read().decode()
                except OSError:
                    pass
                enough.wait(1)
        threads = [threading.Thread(target=ask, args=(name,), daemon=True) for name in names]
        for thread in threads:
            thread.start()
        asking.extend(threads)

    denied = {case: add('d', case, source) for case, source in sources.items()}
    reached = {case: add('n', case, source) for case, source in sources.items()}
    # The services tell streams apart by their case, so these have cases of their own.
    unreadable = add('u', 'unreadable', denied_url('unreadable', 'a.m3u8'))
    relays = {'relay' + kind: add(kind, 'relay', relay % (DENIED, count('relay' + kind, socket.SOCK_STREAM))) for kind in 'du'}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    run([*denied.values(), unreadable, *relays.values()], 15)
    until(lambda: set(relays) <= contacted, 30, 'a relay between servers is refused')
    print('PASS a relay reaches the server that its source names', flush=True)
    until(lambda: '"video"' in statuses.get(denied['plain'], ''), 30, 'a source that leads nowhere denied no longer plays')
    print('PASS a source that leads nowhere denied plays', flush=True)
    # Every stream started before the last request for it ends.
    for thread in asking:
        thread.join()
    wrong = sorted(contacted - set(relays))
    for case in sorted([*denied, 'unreadable']):
        print('%s %s' % ('REACHED' if case in wrong else 'PASS', case), flush=True)
    assert not wrong, ('an input connected to a denied address', wrong)

    # The same sources do get there when the list has another address, so the list stopped them.
    # Only the RTSP server does not: it leads from one host to another, which is this host as well.
    expected = set(sources) - {'plain', 'rtspudp'}
    run(reached.values(), 30)
    deadline = time.monotonic() + 45
    while not expected <= contacted and time.monotonic() < deadline:
        time.sleep(0.1)
    assert expected <= contacted, ('without the list these sources do not reach the address either', sorted(expected - contacted))
    print('PASS every source reaches the address when the list does not have it', flush=True)
    success = True
finally:
    # A request that arrives while the fixture stops starts its stream and session again, after the
    # signal that stops them all.
    enough.set()
    for thread in asking:
        thread.join()
    fixture.close(failed=not success)
    for close in closers:
        close()
