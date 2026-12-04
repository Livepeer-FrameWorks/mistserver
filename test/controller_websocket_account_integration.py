#!/usr/bin/env python3
"""The API WebSocket cannot create the first account.

Only a JSON POST creates the first account of a controller. A login over the API WebSocket goes
through the same check as one over HTTP, so a frame that asks for a new account must be refused
as a GET is, and a JSON POST must still work afterwards.
"""
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

USER, PASSWORD = 'tester', 'made-up password'

f = Fixture(sys.argv[1], None)
f.env.pop('MIST_API_TRUST_LOCAL', None)
f.env['UDP_API'] = 'udp://127.0.0.1:%d' % free_port()
base = 'http://127.0.0.1:%d' % f.api
success = False


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def call(command, post=False):
    """Sends one request over a connection of its own."""
    if post:
        request = urllib.request.Request(base + '/api2', json.dumps(command).encode(), {'Content-Type': 'application/json'})
    else:
        request = urllib.request.Request(base + '/api2?' + urllib.parse.urlencode({'command': json.dumps(command)}))
    with urllib.request.urlopen(request, timeout=5) as response:
        return json.load(response)


def mask(payload):
    key = os.urandom(4)
    size = struct.pack('!BB', 0x81, 0x80 | len(payload)) if len(payload) < 126 else \
        struct.pack('!BBH', 0x81, 0xfe, len(payload))
    return size + key + bytes(byte ^ key[i % 4] for i, byte in enumerate(payload))


def read_frame(connection):
    """Reads one text frame, after the reply to the upgrade if that is still to come."""
    data = b''
    while b'["auth"' not in data or not data.rstrip().endswith(b']'):
        part = connection.recv(4096)
        assert part, data
        data += part
    return json.loads(data[data.index(b'["auth"'):])


def websocket_auth(command):
    """Opens the API WebSocket, sends one login frame and returns the reply to it."""
    with socket.create_connection(('127.0.0.1', f.api), timeout=5) as connection:
        connection.sendall((
            'GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
            'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n\r\n' % base64.b64encode(os.urandom(16)).decode()).encode())
        assert read_frame(connection) == ['auth', False], 'the WebSocket API accepted a client that did not log in'
        connection.sendall(mask(json.dumps(['auth', command]).encode()))
        return read_frame(connection)[1]


try:
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': []},
        'streams': {}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: 'Controller started' in log() and 'Local UDP API bound' in log(), 30, 'the controller did not start')

    create = {'new_username': USER, 'new_password': PASSWORD}
    for frame in (create, dict(create, username=USER, password='x')):
        reply = websocket_auth(frame)
        assert reply.get('status') == 'NOACC', ('a WebSocket frame created the first account', reply.get('status'))
        assert PASSWORD not in json.dumps(reply), 'the reply to a login frame repeats a password'
    assert call({'authorize': create})['authorize']['status'] == 'NOACC', 'there is an account after the WebSocket frames'
    # Positive control: a JSON POST still creates it, and then it can log in over the WebSocket.
    assert call({'authorize': create}, post=True)['authorize']['status'] == 'ACC_MADE', 'a POST cannot create the first account'
    assert websocket_auth({'username': USER, 'password': 'wrong'}).get('status') == 'CHALL'
    print('PASS the WebSocket API did not create the first account')
    success = True
finally:
    f.close(failed=not success)
