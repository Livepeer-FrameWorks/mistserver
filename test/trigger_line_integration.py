#!/usr/bin/env python3
"""A client cannot add lines to the payload of a trigger.

A handler finds the fields of a payload by their line numbers. Each request here has line breaks in
a value that its client chooses; the payload must have as many lines as that of a request without."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import sys
import threading
import time
import urllib.error
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, processes, until
from rtmp_audio_parameter_integration import RTMP
from test_ports import free_port

received = []


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        received.append((self.headers.get('X-Trigger'), body.decode('utf-8', 'replace')))
        self.send_response(200)
        self.send_header('Content-Length', '4')
        self.end_headers()
        self.wfile.write(b'true')

    def log_message(self, *args):
        pass


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    f = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        rtmp = free_port()
        kinds = ('PUSH_REWRITE', 'RTMP_PUSH_REWRITE', 'CONN_PLAY', 'CONN_OPEN', 'CONN_CLOSE', 'USER_NEW', 'PLAY_REWRITE')
        url = 'http://127.0.0.1:%d/' % server.server_port
        rewrite = {'PUSH_REWRITE', 'RTMP_PUSH_REWRITE', 'PLAY_REWRITE'}
        f.start(media='mp4', extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': rtmp}],
                triggers_override={k: [{'handler': url, 'sync': k not in rewrite, 'streams': []}] for k in kinds})

        def listening():
            try:
                socket.create_connection(('127.0.0.1', rtmp), 1).close()
                return True
            except OSError:
                return False
        until(listening, 30, 'the RTMP connector did not start')

        def view(name, query='', agent='viewer'):
            request = urllib.request.Request('http://127.0.0.1:%d/%s?%s' % (f.http, name, query), headers={'User-Agent': agent})
            try:
                with urllib.request.urlopen(request, timeout=20) as response:
                    response.read()
            except (urllib.error.HTTPError, urllib.error.URLError, OSError):
                pass

        def payloads(action, wanted):
            """What the handler gets from an action, once each wanted trigger ran and no other follows."""
            received.clear()
            client = action()
            end = time.monotonic() + 30
            while time.monotonic() < end and not wanted <= {kind for kind, _ in received}:
                time.sleep(0.1)
            missed = wanted - {kind for kind, _ in received}
            assert not missed, ('triggers that did not run within 30 seconds', sorted(missed))
            if client:
                client.sock.close()  # Open until here: a client that is gone gets no media, and runs no CONN_PLAY.
            time.sleep(2)
            return list(received)

        def lines(found):
            count = {}
            for kind, body in found:
                count.setdefault(kind, set()).add(body.count('\n'))
            return count
        plain, forged = {}, {}
        for text, out in (('x', plain), ('x%0Aforged%0D%0Aforged', forged)):
            app = 'live\nforged' if out is forged else 'live'
            seen = payloads(lambda: RTMP(rtmp).publish(f.stream + '+' + text + '?key=' + text), {'RTMP_PUSH_REWRITE', 'PUSH_REWRITE'})
            seen += payloads(lambda: RTMP(rtmp).play(f.stream + '?tkn=' + text), {'PLAY_REWRITE', 'USER_NEW', 'CONN_PLAY'})
            seen += payloads(lambda: view(f.stream + '.mp4', 'tkn=%s' % text), {'PLAY_REWRITE', 'USER_NEW', 'CONN_PLAY', 'CONN_CLOSE'})
            seen += payloads(lambda: RTMP(rtmp, app=app).publish(f.stream + '+y'), {'RTMP_PUSH_REWRITE', 'PUSH_REWRITE'})
            out.update(lines(seen))
        failures = []
        print('payload lines without line breaks in the requests:', plain, flush=True)
        for kind, count in sorted(plain.items()):
            ok = forged.get(kind) == count
            print('%s %s%s' % ('PASS' if ok else 'FAIL', kind, '' if ok else ' has %s instead of %s line breaks' % (forged.get(kind), count)),
                  flush=True)
            if not ok:
                failures.append(kind)
        missing = [k for k in ('PUSH_REWRITE', 'RTMP_PUSH_REWRITE', 'CONN_PLAY', 'USER_NEW', 'PLAY_REWRITE') if k not in plain]
        assert not missing, ('these triggers were not tried', missing)
        assert not failures, failures
        # A handler that still works on a push would start a session while the controller stops.
        until(lambda: len(processes(f.group, 'MistOutRTMP')) <= 1, 30, 'an RTMP handler outlived its client')
        success = True
    finally:
        f.close(failed=not success)
        server.shutdown()


if __name__ == '__main__':
    main()
