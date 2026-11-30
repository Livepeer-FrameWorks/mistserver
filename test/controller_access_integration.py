#!/usr/bin/env python3
"""The controller API only runs commands of a client that logged in, whatever its address is.

"account" uses a configured account: HTTP, WebSocket and UDP requests from this host get nothing
done without a login. "no-account" starts without one: a plain GET cannot create it.
"""
import base64
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

USER, PASSWORD = 'tester', 'made-up password'

mode = sys.argv[1]
f = Fixture(sys.argv[2], None)
f.env.pop('MIST_API_TRUST_LOCAL', None)
udp = free_port()
f.env['UDP_API'] = 'udp://127.0.0.1:%d' % udp
if mode == 'account':
    f.env.update(MIST_API_USERNAME=USER, MIST_API_PASSWORD=PASSWORD)
base = 'http://127.0.0.1:%d' % f.api
success = False


def md5(text):
    return hashlib.md5(text.encode()).hexdigest()


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def call(command, post=False, headers=None, path='/api2'):
    """Sends one request over a connection of its own."""
    if post:
        request = urllib.request.Request(base + path, json.dumps(command).encode(),
                                         dict(headers or {}, **{'Content-Type': 'application/json'}))
    else:
        request = urllib.request.Request(base + path + '?' + urllib.parse.urlencode({'command': json.dumps(command)}),
                                         headers=headers or {})
    with urllib.request.urlopen(request, timeout=5) as response:
        return json.load(response)


def login(password=PASSWORD):
    challenge = call({'authorize': {'username': USER, 'password': ''}})['authorize']['challenge']
    return {'username': USER, 'password': md5(md5(password) + challenge)}


def add(name):
    return {'addstream': {name: {'source': 'push://'}}}


def streams():
    reply = call({'authorize': login(), 'streams': True})
    assert reply['authorize']['status'] == 'OK', reply
    return reply.get('streams') or {}


def websocket_auth():
    """Opens the API WebSocket without a login and returns its first frame."""
    with socket.create_connection(('127.0.0.1', f.api), timeout=5) as connection:
        connection.sendall((
            'GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
            'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n\r\n' % base64.b64encode(os.urandom(16)).decode()).encode())
        data = b''
        while b'["auth"' not in data or b']' not in data.split(b'["auth"', 1)[1]:
            part = connection.recv(4096)
            assert part, data
            data += part
        return data[data.index(b'["auth"'):]


def send_udp(command):
    """Sends a command to the UDP API and returns the reply, if any."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
        client.settimeout(1)
        client.sendto(json.dumps(command).encode(), ('127.0.0.1', udp))
        try:
            return client.recv(65536)
        except socket.timeout:
            return b''


try:
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'prometheus': 'metrics',
        'protocols': []}, 'streams': {}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: 'Controller started' in log() and 'Local UDP API bound' in log(), 30, 'the controller did not start')

    if mode == 'account':
        for number, options in enumerate(({}, {'post': True}, {'path': '/api'}, {'headers': {'X-Real-IP': '127.0.0.1'}})):
            reply = call(dict(add('denied%d' % number), config_backup=True), **options)
            assert set(reply) == {'authorize'} and reply['authorize']['status'] == 'CHALL', (options, reply)
        assert call({'authorize': login('wrong'), **add('deniedwrong')})['authorize']['status'] == 'CHALL'
        assert b'true' not in websocket_auth(), 'the WebSocket API accepted a client that did not log in'

        for command in (add('deniedudp'), {'config_restore': {'streams': add('deniedrestore')['addstream']}},
                        {'config': {'triggers': {'TEST': [{'handler': '/bin/true', 'sync': False}]}}},
                        {'streams': True, 'config_backup': True, 'tag_stream': {'denied': 'kept'}}):
            reply = send_udp(command)
            assert b'password' not in reply and b'streams' not in reply and b'config' not in reply, reply
        time.sleep(1)
        # A login and a command can share a request.
        assert call({'authorize': login(), **add('allowed')})['authorize']['status'] == 'OK'
        assert call({'authorize': login(), **add('allowedpost')}, post=True)['authorize']['status'] == 'OK'
        assert set(streams()) == {'allowed', 'allowedpost'}, streams()
        assert not (call({'authorize': login(), 'config': True})['config'].get('triggers')), 'UDP changed the triggers'

        # MistUtilHealth still gets its answers, and metrics stay readable.
        for question in ('version', 'load'):
            assert set(json.loads(send_udp({question: True, 'config': True}))) == {question}
        with urllib.request.urlopen(base + '/metrics', timeout=5) as response:
            assert response.status == 200
    else:
        create = {'authorize': {'new_username': USER, 'new_password': PASSWORD}}
        assert call(dict(create, **add('denied')))['authorize']['status'] == 'NOACC', 'a GET created the first account'
        send_udp(create)
        assert call(create)['authorize']['status'] == 'NOACC'
        assert call(create, post=True)['authorize']['status'] == 'ACC_MADE', 'a POST cannot create the first account'
        assert call({'authorize': {'new_username': 'second', 'new_password': 'x'}}, post=True)['authorize']['status'] == 'CHALL'
        assert not streams()
    print('PASS ' + mode)
    success = True
finally:
    f.close(failed=not success)
