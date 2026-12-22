#!/usr/bin/env python3
"""The audio parameter of an RTMP viewer selects tracks or adds silence, and never opens anything.

A viewer chooses the parameters of the stream it plays. Each play here asks for audio from a web
server on this host or from a file, a pipe that shows whether anything opened it. Neither may be
reached, the media must play all the same, and silence and track selection must keep working."""
from pathlib import Path
import errno
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port


class Listener:
    """A web server that counts its connections and answers each with an error."""
    def __init__(self):
        self.sock = socket.create_server(('127.0.0.1', 0))
        self.port = self.sock.getsockname()[1]
        self.requests = []
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            with conn:
                conn.settimeout(2)
                try:
                    data = conn.recv(4096)
                    conn.sendall(b'HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n')
                except OSError:
                    data = b''
                self.requests.append(data.split(b'\r\n')[0])


class Pipe:
    """A named pipe that notices when something opens it for reading."""
    def __init__(self, path):
        self.path = str(path)
        os.mkfifo(self.path)
        self.opened = False
        self.done = False
        self.thread = threading.Thread(target=self.watch, daemon=True)
        self.thread.start()

    def watch(self):
        while not self.done and os.path.exists(self.path):
            try:
                os.close(os.open(self.path, os.O_WRONLY | os.O_NONBLOCK))
                self.opened = True
            except OSError as e:
                assert e.errno == errno.ENXIO, e
            time.sleep(0.02)

    def close(self):
        self.done = True
        self.thread.join()


def play(f, ffprobe, port, audio, name='audio'):
    """The type of each track an RTMP viewer that asks for this audio receives."""
    url = 'rtmp://127.0.0.1:%d/play/%s' % (port, f.stream)
    if audio is not None:
        url += '?' + name + '=' + urllib.parse.quote(audio, safe='')
    probe = subprocess.run([ffprobe, '-v', 'error', '-rw_timeout', '15000000', '-analyzeduration', '3000000',
                            '-show_entries', 'stream=codec_type', '-of', 'json', '-i', url], env=f.tool_env,
                           capture_output=True, text=True, timeout=60)
    try:
        return sorted(s['codec_type'] for s in json.loads(probe.stdout).get('streams', []))
    except ValueError:
        return []


def amf(value):
    if value is None:
        return b'\x05'
    if isinstance(value, dict):
        return b'\x03' + b''.join(struct.pack('>H', len(k)) + k.encode() + amf(v) for k, v in value.items()) + b'\0\0\x09'
    if isinstance(value, str):
        return b'\x02' + struct.pack('>H', len(value)) + value.encode()
    return b'\0' + struct.pack('>d', value)


class RTMP:
    """One connection of an RTMP client."""
    def __init__(self, port, app='play'):
        self.sock = socket.create_connection(('127.0.0.1', port), 10)
        self.sock.sendall(b'\x03' + b'\0' * 1536)
        reply = b''
        while len(reply) < 3073:
            data = self.sock.recv(4096)
            assert data, 'the RTMP handshake ended early'
            reply += data
        self.sock.sendall(reply[1:1537])
        self.command('connect', 1.0, {'app': app, 'tcUrl': 'rtmp://127.0.0.1:%d/%s' % (port, app)})
        self.command('createStream', 2.0, None)

    def command(self, *values):
        body = b''.join(amf(v) for v in values)
        chunks = b'\xc3'.join(body[i:i + 128] for i in range(0, len(body), 128))
        self.sock.sendall(b'\x03\0\0\0' + struct.pack('>I', len(body))[1:] + b'\x14' + struct.pack('<I', 1) + chunks)

    def publish(self, name):
        self.command('publish', 3.0, None, name, 'live')
        return self

    def play(self, name):
        self.command('play', 4.0, None, name)
        return self

    def receive(self, seconds):
        """What the server sends until it stops or the time is over."""
        received, end = b'', time.monotonic() + seconds
        self.sock.settimeout(1)
        while time.monotonic() < end:
            try:
                data = self.sock.recv(65536)
            except TimeoutError:
                continue
            except OSError:
                break
            if not data:
                break
            received += data
        self.sock.close()
        return received


def publish_then_play(port, published, params, played):
    """Publishes a stream with these parameters and plays another on one connection. Returns whether it plays."""
    client = RTMP(port).publish(published + '?' + params)
    time.sleep(1)
    return b'NetStream.Play.Start' in client.play(played).receive(6)


def main():
    build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
    f = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        port = free_port()
        server, pipe = Listener(), Pipe(f.root / 'custom.aac')
        f.env['MIST_API_TRUST_LOCAL'] = '1'
        f.start(media='mp4', extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': port}])

        def listening():
            try:
                for listener in (port, f.api):
                    socket.create_connection(('127.0.0.1', listener), 1).close()
                return True
            except OSError:
                return False
        until(listening, 30, 'the RTMP connector and the API did not start')
        pushed = f.stream + 'pushed'
        f.streams.add(pushed)
        f.request({'addstream': {pushed: {'source': 'push://'}}})
        both = ['audio', 'video']
        failures = []

        def expect(name, ok, detail):
            print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else ': %r' % (detail,)), flush=True)
            if not ok:
                failures.append(name)

        plain = play(f, ffprobe, port, None)
        expect('a viewer without the parameter gets both tracks', plain == both, plain)
        address = 'http://127.0.0.1:%d/custom.aac' % server.port
        # The value as sent, encoded once more, as an entry after a track selection, and with a query.
        for shown, audio in (('an address', address), ('an encoded address', urllib.parse.quote(address, safe='')),
                             ('a list with an address', 'none,' + address),
                             ('an address with line breaks', address + '?a=1 HTTP/1.1\r\nHost: x\r\n\r\nPOST /b')):
            server.requests.clear()
            tracks = play(f, ffprobe, port, audio)
            time.sleep(0.5)
            expect(shown + ' is not fetched', not server.requests, (len(server.requests), server.requests[:2]))
            expect(shown + ' still plays the video', 'video' in tracks, tracks)
        for shown, audio in (('a path', pipe.path), ('a file URL', 'file://' + pipe.path)):
            pipe.opened = False
            tracks = play(f, ffprobe, port, audio)
            expect(shown + ' is not opened', not pipe.opened, pipe.path)
            expect(shown + ' still plays the video', 'video' in tracks, tracks)
        server.requests.clear()
        tracks = play(f, ffprobe, port, address, 'replace_audio')
        time.sleep(0.5)
        expect('a viewer cannot replace the audio', not server.requests and tracks == both, (server.requests[:2], tracks))
        # The parameters of a publish stay with the connection, which may then play.
        server.requests.clear()
        plays = publish_then_play(port, pushed, 'replace_audio=' + urllib.parse.quote(address, safe='') +
                                     '&audio=' + urllib.parse.quote(address, safe=''), f.stream)
        time.sleep(0.5)
        expect('a viewer that published first cannot either', not server.requests and plays,
               (len(server.requests), server.requests[:2], plays))
        for audio in ('silent', 'silence'):
            tracks = play(f, ffprobe, port, audio)
            expect(audio + ' adds an audio track', tracks == both, tracks)
        tracks = play(f, ffprobe, port, 'none')
        expect('none leaves the audio out', tracks == ['video'], tracks)
        tracks = play(f, ffprobe, port, 'aac')
        expect('a codec selects its track', tracks == both, tracks)
        pipe.close()
        server.sock.close()
        log = ''.join((f.root / name).read_text(errors='replace') for name in ('controller.log', 'mist.log')
                      if (f.root / name).exists())
        opened = [line for line in log.splitlines() if 'Opening file' in line or 'Error getting URI info' in line]
        expect('the server logs no attempt to open a value', not opened, opened[:3])
        assert not failures, failures
        success = True
    finally:
        f.close(failed=not success)


if __name__ == '__main__':
    main()
