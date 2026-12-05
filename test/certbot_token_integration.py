#!/usr/bin/env python3
"""MistUtilCertbot installs a certificate without a login, and its token allows nothing more.

The UDP API has no login, so the controller ignores configuration changes sent over it.
MistUtilCertbot runs from certbot, outside the controller, and proves that it may set a
certificate with the token that the controller keeps in a file only its own user can read. A
request without that token, with another token, or one that changes more than a certificate or
an ACME challenge, changes nothing. When MistUtilCertbot cannot read the token, it still sends its
request, and a controller that trusts local clients takes it. The deploy hook fails when the
controller did not apply its certificate.
"""
import hashlib
import json
import os
from pathlib import Path
import socket
import stat
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

USER, PASSWORD = 'tester', 'made-up password'

build = Path(sys.argv[1]).resolve()
f = Fixture(build / 'MistController', None)
f.env.pop('MIST_API_TRUST_LOCAL', None)
udp = free_port()
f.env['UDP_API'] = 'udp://127.0.0.1:%d' % udp
f.env.update(MIST_API_USERNAME=USER, MIST_API_PASSWORD=PASSWORD)
https_port, http_port = free_port(), free_port()
token_file = f.root / 'ipc' / 'mist' / 'certbot.token'
success = False


def md5(text):
    return hashlib.md5(text.encode()).hexdigest()


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def call(command):
    request = urllib.request.Request('http://127.0.0.1:%d/api2?%s' % (f.api, urllib.parse.urlencode({'command': json.dumps(command)})))
    with urllib.request.urlopen(request, timeout=5) as response:
        return json.load(response)


def protocols():
    first = call({'authorize': {'username': USER, 'password': ''}, 'config': True})
    if first['authorize'].get('local'):
        return first['config']['protocols']
    challenge = first['authorize']['challenge']
    reply = call({'authorize': {'username': USER, 'password': md5(md5(PASSWORD) + challenge)}, 'config': True})
    assert reply['authorize']['status'] == 'OK', reply
    return reply['config']['protocols']


def configured():
    """The protocols as configured, without the state the controller adds to them."""
    return [{k: v for k, v in p.items() if k not in ('online', 'error')} for p in protocols()]


def raw(connector):
    """The protocol as the controller has it, which an update must name exactly."""
    return [p for p in protocols() if p.get('connector') == connector][0]


def find(connector):
    matches = [p for p in configured() if p.get('connector') == connector]
    assert len(matches) == 1, (connector, configured())
    return matches[0]


def certificate(name):
    directory = f.root / name
    directory.mkdir()
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1', '-subj', '/CN=localhost',
                    '-keyout', str(directory / 'privkey.pem'), '-out', str(directory / 'fullchain.pem')],
                   check=True, capture_output=True, timeout=60)
    return directory


def send(command):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.sendto(json.dumps(command).encode(), ('127.0.0.1', udp))


def unchanged_after(command, what):
    before = configured()
    send(command)
    time.sleep(1.5)
    assert configured() == before, (what, 'changed the configuration', configured())


try:
    old, new = certificate('old'), certificate('new')
    https = {'connector': 'HTTPS', 'port': https_port, 'cert': str(old / 'fullchain.pem'), 'key': str(old / 'privkey.pem')}
    http = {'connector': 'HTTP', 'port': http_port}
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4,
        'protocols': [https, http]}, 'streams': {}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: 'Controller started' in log() and 'Local UDP API bound' in log(), 30, 'the controller did not start')

    # certbot runs this as its deploy hook once it has a certificate.
    hook = subprocess.run([str(build / 'MistUtilCertbot')], env=dict(f.env, RENEWED_LINEAGE=str(new)),
                          capture_output=True, text=True, timeout=60)
    installed = find('HTTPS')
    assert installed.get('cert') == str(new / 'fullchain.pem') and installed.get('key') == str(new / 'privkey.pem'), \
        ('MistUtilCertbot did not install its certificate', hook.returncode, hook.stderr[-3000:], installed)
    assert hook.returncode == 0, ('the deploy hook failed although it installed its certificate', hook.stderr[-3000:])

    mode = token_file.stat().st_mode
    assert stat.S_ISREG(mode) and not mode & (stat.S_IRWXG | stat.S_IRWXO), ('others can read the token', oct(mode))
    token = token_file.read_text()
    assert token not in log(), 'the controller logged its certbot token'

    current = raw('HTTPS')
    other = dict(current, cert=str(old / 'fullchain.pem'), key=str(old / 'privkey.pem'))
    unchanged_after({'updateprotocol': [current, other]}, 'a certificate update without a token')
    unchanged_after({'updateprotocol': [current, other], 'certbot_token': token[:-1] + ('a' if token[-1] != 'a' else 'b')},
                    'a certificate update with another token')
    unchanged_after({'updateprotocol': [current, dict(other, port=free_port())], 'certbot_token': token},
                    'an update that also moves the connector')
    unchanged_after({'updateprotocol': [raw('HTTP'), {'connector': 'HTTPS', 'port': http_port, 'cert': 'x', 'key': 'y'}],
                     'certbot_token': token}, 'an update that replaces the connector')
    unchanged_after({'addprotocol': {'connector': 'HTTP', 'port': 80, 'certbot': 'a:b', 'pubaddr': 'x'}, 'certbot_token': token},
                    'a new connector with more than the challenge')
    unchanged_after({'addprotocol': {'connector': 'HTTP', 'port': free_port(), 'certbot': 'a:b'}, 'certbot_token': token},
                    'a new connector on another port')
    unchanged_after({'addprotocol': {'connector': 'MP4', 'port': 80}, 'certbot_token': token}, 'a new connector of another kind')
    unchanged_after({'config': {'debug': 10}, 'addstream': {'x': {'source': 'push://'}}, 'certbot_token': token},
                    'other commands with the token')

    # Positive controls with the same requests: the token lets a certificate be replaced, and the
    # ACME challenge of an HTTP connector be set, as the auth hook does.
    send({'updateprotocol': [current, other], 'certbot_token': token})
    until(lambda: find('HTTPS').get('cert') == str(old / 'fullchain.pem'), 10, 'the certificate was not replaced')
    replaced = find('HTTPS')
    http_now = raw('HTTP')
    send({'updateprotocol': [http_now, dict(http_now, certbot='made-up:challenge')], 'certbot_token': token})
    until(lambda: find('HTTP').get('certbot') == 'made-up:challenge', 10, 'the ACME challenge was not set')
    assert find('HTTPS') == replaced, 'setting a challenge changed another connector'

    # Without the token, this controller ignores the deploy hook, and the hook says so.
    hidden = token_file.with_name('certbot.token.hidden')
    token_file.rename(hidden)
    ignored = certificate('ignored')
    hook = subprocess.run([str(build / 'MistUtilCertbot')], env=dict(f.env, RENEWED_LINEAGE=str(ignored)),
                          capture_output=True, text=True, timeout=60)
    hidden.rename(token_file)
    assert find('HTTPS') == replaced, 'a deploy hook without the token changed the certificate'
    assert hook.returncode != 0 and 'did not apply the certificate update' in hook.stderr, \
        ('the deploy hook did not report that its certificate was not installed', hook.returncode, hook.stderr[-3000:])

    f.process.terminate()
    f.process.wait(timeout=20)
    assert not token_file.exists(), 'the token outlived its controller'
    print('PASS MistUtilCertbot installed its certificate and its token allowed nothing more', flush=True)

    # A controller that trusts local clients takes a certificate update without the token, so
    # MistUtilCertbot still sends one when it cannot read the token.
    (f.root / 'mist.log').unlink()
    trusted = dict(f.env, MIST_API_TRUST_LOCAL='1')
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=trusted,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: 'Controller started' in log() and 'Local UDP API bound' in log() and token_file.exists(), 30,
          'the trusting controller did not start')
    token_file.unlink()
    third = certificate('third')
    hook = subprocess.run([str(build / 'MistUtilCertbot')], env=dict(trusted, RENEWED_LINEAGE=str(third)),
                          capture_output=True, text=True, timeout=60)
    installed = find('HTTPS')
    assert installed.get('cert') == str(third / 'fullchain.pem') and installed.get('key') == str(third / 'privkey.pem'), \
        ('MistUtilCertbot sent nothing without its token', hook.returncode, hook.stderr[-3000:], installed)
    assert hook.returncode == 0, ('the deploy hook failed although it installed its certificate', hook.stderr[-3000:])
    f.process.terminate()
    f.process.wait(timeout=20)
    print('PASS MistUtilCertbot installed its certificate without its token on a controller that trusts local clients')
    success = True
finally:
    f.close(failed=not success)
