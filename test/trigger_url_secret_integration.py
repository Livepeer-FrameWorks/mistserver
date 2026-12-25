#!/usr/bin/env python3
"""The query of a trigger handler's URL reaches the handler unchanged and is never logged.

A handler can tell its own server apart by a secret in that query. It has to survive a save and a
load of the configuration, and be sent the same for blocking and asynchronous triggers."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import sys
import threading
import time
from controller_capacity_lifecycle_integration import Fixture, until
from rtmp_audio_parameter_integration import RTMP
from test_ports import free_port

received = []


class Handler(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        received.append((self.headers.get('X-Trigger'), self.path, body.decode('utf-8', 'replace')))
        path = self.path.split('?')[0]
        if path == '/closed':
            self.close_connection = True
            return
        self.send_response({'/error': 500, '/moved': 302}.get(path, 200))
        if path == '/moved':
            self.send_header('Location', '/target?' + self.path.split('?', 1)[1])
        if path == '/action':
            self.send_header('X-Mist-Trigger-Action', 'unknown')
        self.send_header('Content-Length', '4')
        self.end_headers()
        self.wfile.write(b'true')

    def log_message(self, *args):
        pass


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = 'http://127.0.0.1:%d' % server.server_port
    f = Fixture(build / 'MistController', ffmpeg)
    f.env['MIST_API_TRUST_LOCAL'] = '1'
    success = False
    failures = []

    def expect(name, ok, detail=''):
        print('%s %s %s' % ('PASS' if ok else 'FAIL', name, '' if ok else detail), flush=True)
        if not ok:
            failures.append(name)

    def query(secret):
        return 'k=' + secret + '-a%2Fb%2Bc%3D%3D&raw=a+b~c/d:e@f,%20g&empty='

    def handlers(secret):
        q = '?' + query(secret)
        failing = [base + '/error', base + '/closed', base + '/moved', base + '/action', 'http://127.0.0.1:%d/none' % free_port()]
        return {
            'RTMP_PUSH_REWRITE': [{'handler': base + '/sync' + q, 'sync': True, 'streams': []}],
            'PUSH_REWRITE': [[base + '/list' + q, True, []]],
            'CONN_OPEN': [{'handler': url + q, 'sync': True, 'streams': []} for url in failing],
            'CONN_CLOSE': [{'handler': base + '/async' + q, 'sync': False, 'streams': []}],
            'SYSTEM_STOP': [{'handler': 'http://127.0.0.1' + q, 'sync': False, 'streams': []}],
        }

    def logs():
        return ''.join((f.root / name).read_text(errors='replace') for name in ('controller.log', 'mist.log') if (f.root / name).exists())
    try:
        rtmp = free_port()
        f.start(extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': rtmp, 'debug': 10}],
                triggers_override=handlers('FIRSTsecret'))

        def listening():
            try:
                socket.create_connection(('127.0.0.1', rtmp), 1).close()
                return True
            except OSError:
                return False
        until(listening, 30, 'the RTMP connector did not start')
        # The API gives out the last messages, which are the start of the connectors here.
        reply = until(lambda: [m for m in json.dumps(f.request({'log': True})['log']).split('], [') if 'CONN_OPEN trigger' in m],
                      10, 'the log of the API has no trigger')
        expect('the log of the API has no secret', not any('FIRSTsecret' in m for m in reply), reply[:2])

        def fire(name, secret):
            received.clear()
            client = RTMP(rtmp).publish(f.stream)
            client.receive(3)
            kinds = {'RTMP_PUSH_REWRITE': '/sync', 'PUSH_REWRITE': '/list', 'CONN_CLOSE': '/async'}
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline and not all(any(r[0] == k for r in received) for k in kinds):
                time.sleep(0.2)
            for kind, path in kinds.items():
                want = path + '?' + query(secret)
                paths = {r[1] for r in received if r[0] == kind}
                expect('%s: %s gets its query unchanged' % (name, kind), paths == {want}, paths)
            expect(name + ': no payload has the secret', not any(secret in r[2] for r in received))
        fire('loaded at the start', 'FIRSTsecret')

        f.request({'config': {'debug': 10, 'triggers': handlers('SECONDsecret')}, 'save': True})
        saved = json.loads((f.root / 'config.json').read_text())['config']['triggers']
        expect('a save keeps the query', query('SECONDsecret') in saved['CONN_CLOSE'][0]['handler'] and
               query('SECONDsecret') in saved['PUSH_REWRITE'][0][0], saved)
        time.sleep(2)
        fire('set over the API', 'SECONDsecret')
        text = (f.root / 'config.json').read_text().replace('SECONDsecret', 'THIRDsecret')
        (f.root / 'config.json').write_text(text)
        f.request({'config_reload': True})
        time.sleep(2)
        fire('loaded from the file', 'THIRDsecret')

        # The configuration is also sent to the UDP API, whose log shows requests, and shown when it cannot be saved.
        host, port = f.env['UDP_API'].rsplit('/', 1)[1].split(':')
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.sendto(json.dumps({'config': {'triggers': handlers('FOURTHsecret')}}).encode(), (host, int(port)))
        until(lambda: 'UDP API: {"config"' in logs(), 10, 'the UDP request was not logged')
        # A directory in place of the file cannot be written by any user; root ignores a read-only file. It is as
        # old as the file, since the controller reloads a configuration that is newer than the one it has.
        config, kept, blocker = f.root / 'config.json', f.root / 'config.kept', f.root / 'config.blocker'
        blocker.mkdir()
        os.utime(blocker, (config.stat().st_atime, config.stat().st_mtime))
        config.rename(kept)
        blocker.rename(config)
        f.request({'config': {'triggers': handlers('FIFTHsecret')}, 'save': True})
        until(lambda: '**End config' in logs(), 20, 'the configuration that could not be saved was not shown')
        config.rmdir()
        kept.rename(config)

        text = logs()
        expect('the triggers are logged', 'Executing PUSH_REWRITE trigger' in text)
        for secret in ('FIRST', 'SECOND', 'THIRD', 'FOURTH', 'FIFTH'):
            lines = [line for line in text.splitlines() if secret + 'secret' in line]
            expect('no log line has the %s secret' % secret.lower(), not lines, [line[:230] for line in lines[:3]] + [len(lines)])
        assert not failures, failures
        success = True
    finally:
        f.close(failed=not success)
        server.shutdown()


if __name__ == '__main__':
    main()
