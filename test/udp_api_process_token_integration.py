#!/usr/bin/env python3
"""The UDP API takes status updates and stream tags only from Mist's own processes.

The UDP API has no login. Mist's processes send trigger statistics, push and process status and
stream and session tags over it; the controller takes those only with the token it keeps in a file
that only its own user can read (Util::processTokenPath), which Util::sendUDPApi adds. Any other
local program that sends them changes nothing. The questions MistUtilHealth asks stay open.

Mode "tokens": forged messages without the token, or with another token, change nothing; the same
messages with the token do, and a trigger that MistOutHTTP runs is counted.
Mode "bind": without local trust the UDP API does not open on an address that other hosts can
reach, and opens on localhost instead; with local trust it opens where it was asked to.
"""
import json
import os
import re
import socket
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

mode, controller = sys.argv[1], sys.argv[2]
f = Fixture(controller, None)
f.env.pop('MIST_API_TRUST_LOCAL', None)
success = False


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def send(port, command):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.sendto(json.dumps(command).encode(), ('127.0.0.1', port))


def ask(port, command, host='127.0.0.1'):
    family = socket.AF_INET6 if ':' in host else socket.AF_INET
    with socket.socket(family, socket.SOCK_DGRAM) as sock:
        sock.settimeout(5)
        sock.sendto(json.dumps(command).encode(), (host, port))
        return json.loads(sock.recv(65536))


def trigger_counts():
    return {name: value.get('count', 0) for name, value in (f.stats().get('triggers') or {}).items()}


def forged(port, stream, name, **token):
    """Sends messages that only Mist's processes may send: a trigger statistic and a stream tag. The
    controller handles nothing else of a message with a trigger statistic, so each goes on its own."""
    send(port, dict({'trigger_stat': {'name': name, 'ms': 1, 'ok': True}}, **token))
    send(port, dict({'tag_stream': {stream: 'forged'}}, **token))


def tagged(stream):
    return "Cannot tag stream '%s'" % stream in log()


def run_tokens():
    port = int(f.env['UDP_API'].rsplit(':', 1)[1])

    class Rewrite(BaseHTTPRequestHandler):
        def do_POST(self):
            self.rfile.read(int(self.headers.get('Content-Length', 0)))
            self.send_response(200)
            self.send_header('Content-Length', '0')
            self.end_headers()

        def log_message(self, *_):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Rewrite)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        f.start(triggers_override={'PLAY_REWRITE': [{'handler': 'http://127.0.0.1:%d/' % server.server_port,
                                                     'sync': True, 'default': ''}]})
        until(lambda: 'Local UDP API bound' in log(), 30, 'the UDP API did not open')
        token_file = f.root / 'ipc' / 'mist' / 'process.token'

        forged(port, 'nokeystream', 'FORGED_NO_TOKEN')
        forged(port, 'wrongkeystream', 'FORGED_WRONG_TOKEN', process_token='a' * 32)
        time.sleep(2)
        counts = trigger_counts()
        assert 'FORGED_NO_TOKEN' not in counts, ('a trigger statistic without the token was counted', counts)
        assert 'FORGED_WRONG_TOKEN' not in counts, ('a trigger statistic with another token was counted', counts)
        assert not tagged('nokeystream'), 'a stream tag without the token was taken'
        assert not tagged('wrongkeystream'), 'a stream tag with another token was taken'
        print('PASS status updates and stream tags without the token change nothing', flush=True)

        version = ask(port, {'version': True})
        assert 'version' in version, ('MistUtilHealth can no longer ask for the version', version)
        print('PASS the version question needs no token', flush=True)

        token = token_file.read_text()
        assert token and token not in log(), 'the controller logged the token of its processes'
        forged(port, 'keyedstream', 'FORGED_WITH_TOKEN', process_token=token)
        until(lambda: 'FORGED_WITH_TOKEN' in trigger_counts(), 10, 'a trigger statistic with the token was not counted')
        until(lambda: tagged('keyedstream'), 10, 'a stream tag with the token was not taken')
        print('PASS the same messages with the token are taken', flush=True)

        # MistOutHTTP runs PLAY_REWRITE for a stream info request and reports it over the UDP API.
        try:
            with urllib.request.urlopen('http://127.0.0.1:%d/json_somestream.js' % f.http, timeout=10) as response:
                response.read()
        except urllib.error.HTTPError:
            pass
        until(lambda: trigger_counts().get('PLAY_REWRITE', 0) >= 1, 10,
              'the trigger statistic of MistOutHTTP was not counted')
        assert token not in log(), 'the token of the processes reached the log'
        print('PASS the trigger statistic that MistOutHTTP sends is counted', flush=True)
    finally:
        server.shutdown()


def bound_address():
    found = until(lambda: re.search(r'Local UDP API bound(?: successfully)? on (\S+)', log()), 30,
                  'the UDP API did not open')
    return found.group(1)


def run_bind():
    global f
    port = free_port()
    f.env['UDP_API'] = 'udp://0.0.0.0:%d' % port
    f.start()
    address = bound_address()
    assert address.startswith(('127.', '[::1]', '::1', '[::ffff:127.')), (
        'the UDP API opened on an address other hosts can reach without local trust', address)
    assert 'Not opening the local UDP API on 0.0.0.0' in log(), 'the refusal was not logged'
    host = address.rsplit(':', 1)[0].strip('[]')
    assert 'version' in ask(port, {'version': True}, host), 'the UDP API on localhost does not answer'
    print('PASS without local trust the UDP API opens on %s instead of 0.0.0.0' % address, flush=True)
    f.close()

    f = Fixture(controller, None)
    port = free_port()
    f.env.update(MIST_API_TRUST_LOCAL='1', UDP_API='udp://0.0.0.0:%d' % port)
    f.start()
    address = bound_address()
    assert address.startswith(('0.0.0.0', '[::]', '::')), ('with local trust the UDP API did not open where asked', address)
    print('PASS with local trust the UDP API opens on %s' % address, flush=True)


try:
    {'tokens': run_tokens, 'bind': run_bind}[mode]()
    success = True
finally:
    f.close(failed=not success)
