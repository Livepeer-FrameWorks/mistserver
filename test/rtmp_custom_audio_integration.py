#!/usr/bin/env python3
"""A push that replaces its audio with an AAC file sends only frames that are whole in that file.

Every push goes to a receiver on this host. A valid file must arrive as it is. A file that ends in
the middle of a frame, or that holds anything else, must neither add bytes that are not in it nor
keep the push busy: the video still arrives."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import contextlib
import subprocess
import sys
import threading
import time
import urllib.parse
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port


def frame(size, payload=b'\x21', rate=4, channels=2, claim=None):
    """An ADTS frame of size bytes in total, whose header says claim bytes."""
    n = size if claim is None else claim
    head = bytes([0xff, 0xf1, 0x40 | rate << 2 | channels >> 2, (channels & 3) << 6 | n >> 11, n >> 3 & 0xff,
                  (n & 7) << 5 | 0x1f, 0xfc])
    return head + payload * (size - 7)


VALID = frame(200) + frame(180) + frame(220)
FILES = {
    '/valid.aac': VALID,
    '/truncated.aac': VALID + frame(40, claim=8000),
    '/onlytruncated.aac': frame(40, claim=8000),
    '/garbage.aac': b'<html>this is no audio</html>' * 20,
    '/garbageafter.aac': VALID + b'garbage' * 40,
    '/short.aac': b'\xff\xf1\x50',
    '/header.aac': frame(7),
    '/zero.aac': VALID + frame(7, claim=0) + b'\0' * 20,
    '/norate.aac': frame(200, rate=15) + VALID,
    '/empty.aac': b'',
}


class Handler(BaseHTTPRequestHandler):
    def answer(self, body):
        data = FILES[urllib.parse.urlsplit(self.path).path]
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        if body:
            self.wfile.write(data)

    def do_GET(self):
        self.answer(True)

    def do_HEAD(self):
        self.answer(False)

    def log_message(self, *args):
        pass


def push(f, build, ffmpeg, audio):
    """The payload sizes per stream that a receiver gets of a push with this audio, and its exit code."""
    port = free_port()
    out = f.root / ('received-%d' % port)
    with open(out, 'wb') as received, open(f.root / 'receiver.log', 'ab') as log:
        receiver = subprocess.Popen([ffmpeg, '-v', 'error', '-listen', '1', '-i', 'rtmp://127.0.0.1:%d/live/x' % port,
                                     '-map', '0', '-c', 'copy', '-f', 'framecrc', '-'], env=f.tool_env,
                                    stdin=subprocess.DEVNULL, stdout=received, stderr=log)
        # A probe would use up the one connection the receiver takes.
        time.sleep(1.5)
        quoted = urllib.parse.quote(audio, safe='')
        target = 'rtmp://127.0.0.1:%d/live/x?video=all&audio=%s&replace_audio=%s' % (port, quoted, quoted)
        sender = subprocess.Popen([str(build / 'MistOutRTMP'), '-s', f.stream, target], env=f.env, stdout=f.log,
                                  stderr=subprocess.STDOUT)
        try:
            code = sender.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = 'still running'
            sender.kill()
            sender.wait()
        finally:
            with contextlib.suppress(subprocess.TimeoutExpired):
                receiver.wait(timeout=5)
            if receiver.poll() is None:
                receiver.kill()
                receiver.wait()
    kinds, sizes = {}, {'video': [], 'audio': []}
    for line in out.read_text().splitlines():
        if line.startswith('#media_type'):
            index, kind = line[len('#media_type'):].split(':')
            kinds[index.strip()] = kind.strip()
        elif not line.startswith('#'):
            fields = [x.strip() for x in line.split(',')]
            sizes.setdefault(kinds.get(fields[0], '?'), []).append(int(fields[4]))
    return sizes, code


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    f = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        f.start(media='mp4')
        failures = []
        for path in FILES:
            sizes, code = push(f, build, ffmpeg, 'http://127.0.0.1:%d%s' % (server.server_port, path))
            whole = {193, 173, 213} if FILES[path].startswith(VALID) else set()
            got = set(sizes['audio'])
            for name, ok in (('ends by itself', code == 0), ('sends the video', bool(sizes['video'])),
                             ('sends only the whole frames of the file', got == whole)):
                detail = '' if ok else ': exit %s, %d video and %d audio packets, audio sizes %s' % (
                    code, len(sizes['video']), len(sizes['audio']), sorted(got)[:8])
                print('%s %s %s%s' % ('PASS' if ok else 'FAIL', path, name, detail), flush=True)
                if not ok:
                    failures.append(path + ' ' + name)
        # A push's target may come from whoever owns the stream, so it cannot name files of this host.
        local = f.root / 'local.aac'
        local.write_bytes(VALID)
        for source in (str(local), 'file://' + str(local)):
            sizes, code = push(f, build, ffmpeg, source)
            ok = code == 0 and bool(sizes['video']) and not sizes['audio']
            print('%s a push does not send the file %s' % ('PASS' if ok else 'FAIL', source), flush=True)
            if not ok:
                failures.append(source)
        assert not failures, failures
        success = True
    finally:
        f.close(failed=not success)
        server.shutdown()


if __name__ == '__main__':
    main()
