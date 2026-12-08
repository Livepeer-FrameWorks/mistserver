#!/usr/bin/env python3
"""A connector hands a request to another connector whole, and without showing it to anyone else.

Real programs handle every request. The probe connector reports what it got. Each request is sent
twice over one connection: the first is handed over to the probe, which answers the second itself,
so both reports have to be the same. The process that handled the first request is then still
running, and its arguments, its environment and those of its children are searched, as are the
logs of the fixture. Every secret here is made up.

usage: http_handover_integration.py MODE BUILD_DIR PROBE [OLD_BUILD_DIR OLD_PROBE]

new-starts-old and old-starts-new need the programs of an older version, like v0.3.44.
"""
import base64
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
from controller_capacity_lifecycle_integration import Fixture, owned_descendants, until
from test_ports import free_port

mode = sys.argv[1]
build, probe = (Path(arg).resolve() for arg in sys.argv[2:4])
old_build, old_probe = (Path(arg).resolve() for arg in sys.argv[4:6]) if len(sys.argv) > 5 else (None, None)
LINUX = Path('/proc/self/environ').exists()

TAG = os.urandom(6).hex()
SECRETS = {name: (name + '/+' + TAG + os.urandom(9).hex() + '==~' + name).encode()
           for name in ('authorization', 'cookie', 'proxyauth', 'custom', 'query', 'body', 'frame')}
# The name in a URL can be a stream key. Mist allows only these characters in one.
SECRETS['path'] = ('key' + TAG + os.urandom(9).hex()).encode()
SECRETS['path2'] = ('second' + TAG + os.urandom(9).hex()).encode()


def forms(secret):
    """Yields how a secret can appear: as it is, URL encoded, and in base64 at every alignment."""
    quoted = urllib.parse.quote_from_bytes(secret, safe='').encode()
    plain = {secret, quoted, quoted.replace(b'%2F', b'%2f').replace(b'%2B', b'%2b').replace(b'%3D', b'%3d'),
             urllib.parse.quote_from_bytes(secret, safe='/:=@[]').encode()}
    yield from plain
    for text in plain:
        for offset in range(3):
            encoded = base64.b64encode(b'\0' * offset + text)
            # Only the characters that depend on nothing but the secret.
            start = (offset * 8 + 5) // 6
            end = (offset + len(text)) * 8 // 6
            yield encoded[start:end]
            yield encoded[start:end].replace(b'+', b'-').replace(b'/', b'_')


NEEDLES = [(name, form) for name, secret in SECRETS.items() for form in forms(secret)]


def found(data):
    return sorted({name for name, form in NEEDLES if form in data})


# The search has to find every secret in base64, wherever it starts.
for _name, _secret in SECRETS.items():
    for _pad in range(3):
        assert _name in found(base64.b64encode(b'x' * _pad + _secret + b'yz')), 'the search misses base64'


def command_of(pid):
    """Returns the arguments of a process, or nothing when it does not run any more."""
    if LINUX:
        try:
            return Path('/proc/%d/cmdline' % pid).read_bytes()
        except (FileNotFoundError, ProcessLookupError):
            return b''
    return subprocess.run(['ps', '-ww', '-o', 'command=', '-p', str(pid)], capture_output=True).stdout


def environment_of(pid):
    """Returns the environment of a process. On macOS it comes after the arguments."""
    if LINUX:
        return Path('/proc/%d/environ' % pid).read_bytes()
    return subprocess.run(['ps', '-Eww', '-o', 'command=', '-p', str(pid)], capture_output=True).stdout


def recv_exact(connection, size):
    data = b''
    while len(data) < size:
        part = connection.recv(min(1 << 20, size - len(data)))
        assert part, ('the connection closed after', data[:500])
        data += part
    return data


def read_head(connection):
    data = b''
    while not data.endswith(b'\r\n\r\n'):
        part = connection.recv(1)
        if not part:
            return data
        data += part
    return data


def read_response(connection, body=True):
    head = read_head(connection)
    assert head.startswith(b'HTTP/'), ('no response', head)
    length = 0
    for line in head.split(b'\r\n')[1:]:
        if line.lower().startswith(b'content-length:'):
            length = int(line.split(b':')[1])
    return int(head.split()[1]), head, recv_exact(connection, length) if body else b''


def report(connection):
    status, head, body = read_response(connection)
    assert status == 200, (head, body[:300])
    return json.loads(body)


def build_request(method='GET', path=None, version='1.1', body=None, chunked=False, extra=()):
    path = path or '/' + SECRETS['path'].decode() + '.probe'
    query = urllib.parse.urlencode({'plain': 'a b', 'secret': SECRETS['query'].decode()})
    lines = ['%s %s?%s HTTP/%s' % (method, path, query, version), 'Host: handover.example',
             'Authorization: Basic ' + SECRETS['authorization'].decode(),
             'Cookie: other=1; session=' + SECRETS['cookie'].decode(),
             'Proxy-Authorization: Basic ' + SECRETS['proxyauth'].decode(),
             'X-Custom-Token: ' + SECRETS['custom'].decode(), 'Connection: keep-alive', *extra]
    if chunked:
        lines.append('Transfer-Encoding: chunked')
    elif body is not None:
        lines.append('Content-Length: %d' % len(body))
    data = ('\r\n'.join(lines) + '\r\n\r\n').encode()
    if chunked:
        for start in range(0, len(body), 5000):
            part = body[start:start + 5000]
            data += b'%x\r\n' % len(part) + part + b'\r\n'
        return data + b'0\r\n\r\n'
    return data + (body or b'')


def binary_body(size):
    """Bytes of every value, with the secret at both ends."""
    secret = SECRETS['body']
    filler = os.urandom(max(0, size - 2 * len(secret) - 256))
    return secret + bytes(range(256)) + filler + secret


def check_request(got, sent_body, method):
    """Checks that a reported request has everything that was sent."""
    raw = base64.b64decode(got['request'])
    head, _, body = raw.partition(b'\r\n\r\n')
    assert head.startswith(method.encode() + b' '), head[:200]
    for name in ('authorization', 'cookie', 'proxyauth', 'custom'):
        assert SECRETS[name] in head, ('missing from the request', name, head)
    target = head.split()[1].decode()
    query = urllib.parse.parse_qs(urllib.parse.urlsplit(target).query)
    assert query['secret'] == [SECRETS['query'].decode()] and query['plain'] == ['a b'], target
    assert body == (sent_body or b''), ('another body', len(body), len(sent_body or b''))


class Handover(Fixture):
    def __init__(self, build, probe):
        super().__init__(build / 'MistController', None)
        self.env['UDP_API'] = 'udp://127.0.0.1:0'
        self.env['HANDOVER_PROBE_PYTHON'] = sys.executable
        self.env['MIST_API_TRUST_LOCAL'] = '1'
        self.https = free_port()
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        for name in ('MistController', 'MistOutHTTP', 'MistOutHTTPS', 'MistOutJSON', 'MistSession', 'MistUtilNuke',
                     'MistUtilLog'):
            shutil.copy2(build / name, self.bin / name)
        shutil.copy2(probe, self.bin / 'MistOutHandoverProbe')
        # The programs find the libraries of the build relative to where they are.
        for path in build.iterdir():
            if path.is_dir() and path.name in ('lib', 'subprojects'):
                (self.bin / path.name).symlink_to(path)
        # The probe comes from the test directory of the build and looks for its libraries one level up.
        for name in ('lib', 'subprojects'):
            if (build / name).is_dir():
                (self.root / name).symlink_to(build / name)
        self.controller = str(self.bin / 'MistController')

    def start_handover(self, tls=False, admin=None):
        protocols = [{'connector': 'HTTP', 'interface': '127.0.0.1', 'port': self.http, 'debug': 6},
                     {'connector': 'JSON', 'debug': 6}, {'connector': 'HandoverProbe', 'debug': 6}]
        if tls:
            key, cert = self.root / 'key.pem', self.root / 'cert.pem'
            subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj',
                            '/CN=localhost', '-keyout', str(key), '-out', str(cert)],
                           check=True, capture_output=True, timeout=60)
            protocols.append({'connector': 'HTTPS', 'interface': '127.0.0.1', 'port': self.https, 'cert': [str(cert)],
                              'key': str(key), 'debug': 6})
        config = {'config': {'controller': {'interface': '127.0.0.1', 'port': self.api, 'username': None},
                             'debug': 6, 'protocols': protocols}, 'streams': {}}
        if admin is not None:
            config['admin_http'] = admin
        path = self.root / 'config.json'
        path.write_text(json.dumps(config))
        self.process = subprocess.Popen([self.controller, '-c', str(path), '-L', str(self.root / 'mist.log')],
                                        env=self.env, stdin=subprocess.DEVNULL, stdout=self.log,
                                        stderr=subprocess.STDOUT, start_new_session=True)
        self.group = os.getpgid(self.process.pid)

        def listening(port):
            with socket.socket() as attempt:
                return attempt.connect_ex(('127.0.0.1', port)) == 0
        for port in (self.http, self.api, *((self.https,) if tls else ())):
            until(lambda: listening(port), 30, 'nothing listens on port %d' % port)
        time.sleep(1)

    def connect(self, port=None, tls=False):
        connection = socket.create_connection(('127.0.0.1', port or (self.https if tls else self.http)), timeout=20)
        if tls:
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            connection = context.wrap_socket(connection)
        return connection

    def handler(self, connection):
        """Makes MistOutHTTP answer a first request, so it is what hands over the next one."""
        connection.sendall(b'GET /crossdomain.xml HTTP/1.1\r\nHost: handover.example\r\n\r\n')
        assert read_response(connection)[0] == 200

    def search(self, pid, leaks):
        """Searches a running process, its children and everything else of this fixture."""
        assert b'MistOutHandoverProbe' in command_of(pid), ('no handover happened', command_of(pid)[:300])
        processes = owned_descendants([self.process.pid, pid])
        processes.update({self.process.pid: None, pid: None})
        # Without this, a search that cannot read an environment would find nothing in it.
        assert str(self.root).encode() in environment_of(pid), 'cannot read the environment of the connector'
        for other in processes:
            try:
                command, environment = command_of(other), environment_of(other)
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                continue
            name = command.replace(b'\0', b' ').split(b' ')[0].decode(errors='replace').rsplit('/', 1)[-1]
            if found(command):
                leaks.add((name, 'arguments', tuple(found(command))))
            if not LINUX:
                environment = environment.replace(command.strip(), b'')
            if found(environment):
                leaks.add((name, 'environment', tuple(found(environment))))
        assert b'MistOutHandoverProbe' in command_of(pid), 'the connector stopped during the search'

    def search_child(self, got, leaks):
        child = got['child']
        assert child > 0 and b'time.sleep(120)' in command_of(child), 'the connector has no running child'
        environment = environment_of(child)
        assert str(self.root).encode() in environment, 'cannot read the environment of the child'
        if found(command_of(child) + environment):
            leaks.add(('child', 'arguments or environment', tuple(found(command_of(child) + environment))))

    def search_logs(self, leaks):
        text = b''.join(path.read_bytes() for path in self.root.glob('*.log'))
        assert b'MistOutHandoverProbe' in text or b'HandoverProbe' in text, 'the logs do not show the connector'
        for line in text.splitlines():
            if found(line):
                fields = line.split(b'|')
                where = (fields[1] + b' ' + fields[3]).decode(errors='replace') if len(fields) > 4 else 'plain'
                leaks.add(('log', where, tuple(found(line))))

    def finish(self, leaks):
        self.search_logs(leaks)
        assert not leaks, ('secrets are visible', sorted(leaks))


def exchange(f, leaks, method='GET', body=None, tls=False, version='1.1', chunked=False, extra=()):
    request = build_request(method, body=body, version=version, chunked=chunked, extra=extra)
    with f.connect(tls=tls) as connection:
        f.handler(connection)
        connection.sendall(request)
        handed = report(connection)
        f.search(handed['pid'], leaks)
        f.search_child(handed, leaks)
        assert handed['unnamed_files'] == 0, 'the connector kept the file of the handover open'
        check_request(handed, body, method)
        connection.sendall(request)
        direct = report(connection)
    assert direct['pid'] == handed['pid'], 'the second request was handed over as well'
    assert handed == direct, ('the handover changed the request', len(str(handed)), len(str(direct)))


def mask(payload, opcode=1):
    key = os.urandom(4)
    size = struct.pack('!BB', 0x80 | opcode, 0x80 | len(payload)) if len(payload) < 126 else \
        struct.pack('!BBH', 0x80 | opcode, 0xfe, len(payload))
    return size + key + bytes(byte ^ key[i % 4] for i, byte in enumerate(payload))


def read_frame(connection):
    _, size = recv_exact(connection, 2)
    if size == 126:
        size, = struct.unpack('!H', recv_exact(connection, 2))
    elif size == 127:
        size, = struct.unpack('!Q', recv_exact(connection, 8))
    return recv_exact(connection, size)


def websocket(f, leaks, tls=False):
    """The first frame is sent together with the upgrade request, whose length says where it ends."""
    key = base64.b64encode(os.urandom(16)).decode()
    request = build_request(body=b'', extra=('Upgrade: websocket', 'Sec-WebSocket-Version: 13', 'Sec-WebSocket-Key: ' + key))
    request = request.replace(b'Connection: keep-alive', b'Connection: Upgrade')
    with f.connect(tls=tls) as connection:
        f.handler(connection)
        connection.sendall(request + mask(SECRETS['frame']))
        head = read_head(connection)
        assert b' 101 ' in head.split(b'\r\n')[0] + b' ', head
        got = json.loads(read_frame(connection))
        check_request(got, None, 'GET')
        assert read_frame(connection) == SECRETS['frame'], 'the early frame was lost'
        f.search(got['pid'], leaks)
        f.search_child(got, leaks)
        assert got['unnamed_files'] == 0
        connection.sendall(mask(b'later'))
        assert read_frame(connection) == b'later'


def large_requests(f):
    """Requests that are larger than 64 KiB, and than any pipe can hold."""
    leaks = set()
    f.start_handover()
    pipe_limit = 1 << 20
    if Path('/proc/sys/fs/pipe-max-size').exists():
        pipe_limit = int(Path('/proc/sys/fs/pipe-max-size').read_text())
    for size in (100000, pipe_limit + 300000):
        # The connector hands over the part of the body that arrived. The rest follows later.
        exchange(f, leaks, 'POST', binary_body(size))
        # It reads all headers before it hands them over.
        exchange(f, leaks, extra=['X-Large-%d: %s' % (i, os.urandom(4000).hex()) for i in range(size // 8000 + 1)])
    f.finish(leaks)


def run_requests(f, tls=False):
    leaks = set()
    f.start_handover(tls=tls)

    exchange(f, leaks, tls=tls)
    exchange(f, leaks, 'POST', binary_body(2000), tls=tls)
    exchange(f, leaks, 'PUT', binary_body(2000), tls=tls, chunked=True)
    if not tls:
        exchange(f, leaks, version='1.0')
        exchange(f, leaks, 'OPTIONS')
        # HEAD has a report that cannot be seen, so the next request on the connection shows the rest.
        with f.connect() as connection:
            f.handler(connection)
            connection.sendall(build_request('HEAD'))
            assert read_response(connection, body=False)[0] == 200
            connection.sendall(build_request())
            got = report(connection)
            check_request(got, None, 'GET')
            f.search(got['pid'], leaks)
    websocket(f, leaks, tls=tls)

    # Requests that arrive together. The third has another stream, so it is handed over as well.
    with f.connect(tls=tls) as connection:
        f.handler(connection)
        body = binary_body(3000)
        other = '/' + SECRETS['path2'].decode() + '.probe'
        connection.sendall(build_request(body=b'') + build_request('POST', body=body) +
                           build_request(path=other, body=b''))
        answers = [report(connection) for _ in range(3)]
        for answer, sent, method in zip(answers, (None, body, None), ('GET', 'POST', 'GET')):
            check_request(answer, sent, method)
        assert [answer['stream'] for answer in answers] == [SECRETS[name].decode() for name in ('path', 'path', 'path2')]
        f.search(answers[2]['pid'], leaks)

    # The parser takes what follows a request without a length as its body. A handover keeps that.
    if not tls:
        extra = build_request(path='/plain.probe') + b'POST /more'
        with f.connect() as connection:
            f.handler(connection)
            connection.sendall(extra)
            handed = report(connection)
        ours, _ = run_probe(['--stream', 'plain'])
        with ours:
            ours.sendall(extra)
            direct = report(ours)
        assert handed['request'] == direct['request'], (handed, direct)

    # A client that leaves partway through a body does not keep the connector running.
    connection = f.connect(tls=tls)
    f.handler(connection)
    known = set(owned_descendants([f.process.pid]))
    connection.sendall(build_request('POST', body=binary_body(50000))[:-20000])
    time.sleep(1)
    connection.close()
    until(lambda: not any(b'MistOutHandoverProbe' in command_of(pid) and b'--ip' in command_of(pid)
                          for pid in set(owned_descendants([f.process.pid])) - known), 15,
          'a connector kept running after its client left')
    f.finish(leaks)


def failed_start(f):
    """A connector that cannot be started gets an answer, and does not stop the next request."""
    f.start_handover()
    leaks = set()
    connector = f.bin / 'MistOutHandoverProbe'
    kept = f.root / 'kept'
    connector.rename(kept)
    with f.connect() as connection:
        f.handler(connection)
        connection.sendall(build_request('POST', body=binary_body(2000)))
        status, head, body = read_response(connection)
        assert status in (404, 500, 503) and not found(head + body), (head, body)
    kept.rename(connector)
    exchange(f, leaks)
    f.finish(leaks)


# Makes a handover file and starts the probe in its own place. Arguments: the probe, what is wrong
# with the handover, and the stream name.
LAUNCHER = r'''
import os, socket, struct, sys, tempfile
probe, case, stream = sys.argv[1], sys.argv[2], sys.argv[3].encode()
request = b'GET /' + stream + b'.probe HTTP/1.1\r\nHost: handover.example\r\n\r\n'
nonce = os.urandom(16).hex().encode()
pid = os.getpid() + (case == 'pid')
magic = b'MistReq2' if case == 'magic' else b'MistReq1'
content = struct.pack('=8s32sQQQ', magic, nonce, pid, len(stream), len(request)) + stream + request
if case == 'short': content = content[:-5]
if case == 'long': content += b'x'
if case == 'empty': content = b''
if case == 'header': content = content[:20]
if case == 'named':
    fd = os.open(os.path.join(os.path.dirname(sys.argv[0]), 'named'), os.O_RDWR | os.O_CREAT, 0o600)
else:
    handle = tempfile.TemporaryFile()
    fd = os.dup(handle.fileno())
os.write(fd, content)
if case == 'pipe':
    fd, writer = os.pipe()
    os.write(writer, content)
if case == 'socket':
    ends = socket.socketpair()
    ends[1].sendall(content)
    fd = os.dup(ends[0].fileno())
os.set_inheritable(fd, True)
number = {'closed': '250', 'input': '0', 'errors': '2', 'huge': '4294967299', 'negative': '-1', 'nothing': '',
          'text': '%dx' % fd}.get(case, str(fd))
if case == 'nonce': nonce = nonce[:-1] + (b'0' if nonce[-1:] != b'0' else b'1')
placeholder = 'T1BUSU9OUyAqIEhUVFAvMS4wDQoNCg=='
if case == 'placeholder': placeholder = 'R0VU'
argument = placeholder + ':' + number
if case != 'no-nonce': argument += ':' + nonce.decode()
os.execv(probe, [probe, '--ip', '127.0.0.1', '--prequest', argument])
'''


def run_probe(args, program=None, before=()):
    """Runs the probe on a socket of its own, as a handover would, and returns our end of it."""
    ours, theirs = socket.socketpair()
    ours.settimeout(10)
    command = [str(program or f.bin / 'MistOutHandoverProbe'), *(before or ('--ip', '127.0.0.1')), *args]
    with theirs:
        child = subprocess.Popen(command, stdin=theirs, stdout=theirs, stderr=f.log, env=f.env)
    f.children.append(child)
    return ours, child


def descriptor_arguments(f):
    """An argument only makes the connector read a file that a handover made."""
    f.start_handover()
    # What a program of the old version passes, and what it does with it.
    request = build_request()
    ours, child = run_probe(['--stream', SECRETS['path'].decode(), '--prequest', base64.b64encode(request).decode()])
    with ours:
        got = report(ours)
        check_request(got, None, 'GET')
        assert got['stream'] == SECRETS['path'].decode()
        assert got['pid'] == child.pid, 'an old handover started the connector again'
    # Every case changes one thing about a handover that works.
    launcher = f.root / 'launcher.py'
    launcher.write_text(LAUNCHER)
    secret = SECRETS['path'].decode()
    for case in ('valid', 'named', 'socket', 'pipe', 'closed', 'input', 'errors', 'huge', 'negative', 'text', 'nothing',
                 'no-nonce', 'nonce', 'pid', 'magic', 'short', 'long', 'empty', 'header', 'placeholder'):
        ours, child = run_probe([str(f.bin / 'MistOutHandoverProbe'), case, secret], program=sys.executable,
                                before=[str(launcher)])
        with ours:
            if case == 'valid':
                got = report(ours)
                assert got['stream'] == secret and got['pid'] == child.pid and not got['unnamed_files'], got
                assert SECRETS['query'] not in base64.b64decode(got['request'])
                assert b'GET /' + secret.encode() in base64.b64decode(got['request']), got
                continue
            status, head, body = read_response(ours)
            assert status == 500 and b'no-store' in head and not found(head + body), (case, head, body)
            assert ours.recv(100) == b'', (case, 'the connection stayed open')
        assert child.wait(timeout=10) is not None, case
    # What a viewer sends through an old program is never an argument for a descriptor.
    ours, child = run_probe(['--prequest', base64.b64encode(
        b'GET /a.probe?x=T1BUSU9OUyAqIEhUVFAvMS4wDQoNCg==:3:x HTTP/1.1\r\n\r\n').decode()])
    with ours:
        assert read_response(ours)[0] == 200


def replace(path, source, libraries, source_build):
    """Replaces one program, and the link to the libraries that it looks for, like an update does."""
    temporary = path.with_name('replacement')
    shutil.copy2(source, temporary)
    for name in ('lib', 'subprojects'):
        link = libraries / (name + '.new')
        if (source_build / name).is_dir():
            link.symlink_to(source_build / name)
            os.replace(link, libraries / name)
    os.replace(temporary, path)


def new_starts_old(f):
    """A new program that starts an old one. The old one gets none of the request."""
    f.start_handover(tls=True)
    leaks = set()
    key = base64.b64encode(os.urandom(16)).decode()
    upgrade = build_request(extra=('Upgrade: websocket', 'Sec-WebSocket-Version: 13', 'Sec-WebSocket-Key: ' + key))
    upgrade = upgrade.replace(b'Connection: keep-alive', b'Connection: Upgrade')
    programs = (('MistOutHandoverProbe', f.root, old_probe, probe, '.probe'),
                ('MistOutJSON', f.bin, old_build / 'MistOutJSON', build / 'MistOutJSON', '.json'))
    requests = (('GET', build_request()), ('POST', build_request('POST', body=binary_body(2000))),
                ('HEAD', build_request('HEAD')), ('WebSocket', upgrade))
    large = ('large POST', build_request('POST', body=binary_body(200000)))
    runs = [(False, program, request) for program in programs for request in requests + (large,)]
    # MistOutHTTPS cannot pass on a large request to MistOutHTTP, which is before any handover.
    runs += [(True, program, request) for program in programs for request in requests]
    for tls, (name, libraries, old, new, suffix), (label, request) in runs:
        request = request.replace(b'.probe?', suffix.encode() + b'?', 1)
        before = set(owned_descendants([f.process.pid]))
        with f.connect(tls=tls) as connection:
            f.handler(connection)
            # HTTPS starts MistOutHTTP itself.
            pids = [pid for pid in set(owned_descendants([f.process.pid])) - before
                    if command_of(pid).replace(b'\0', b' ').split(b' ')[0].endswith(b'/MistOutHTTP')]
            assert len(pids) == 1, pids
            # This process has loaded its own libraries already.
            replace(f.bin / name, old, libraries, old_build)
            try:
                connection.sendall(request)
                status, head, body = read_response(connection)
                print('%s, %s, %s: %d, %d byte body' % (name, 'HTTPS' if tls else 'HTTP', label, status, len(body)))
                assert status == 415 and not found(head + body), (name, label, head, body)
                assert b'no-store' in head, (name, label, 'the response can be cached', head)
                try:
                    assert connection.recv(100) == b'', (name, label, 'more than one response')
                except ConnectionResetError:
                    pass
            finally:
                replace(f.bin / name, new, libraries, build)
        until(lambda: not command_of(pids[0]) if not LINUX else not Path('/proc/%d' % pids[0]).exists(), 10,
              'the old program kept running, and with it the descriptor')
        # The next request works.
        if suffix == '.probe':
            with f.connect(tls=tls) as connection:
                f.handler(connection)
                connection.sendall(build_request())
                check_request(report(connection), None, 'GET')
    log = (f.root / 'mist.log').read_bytes()
    for name in (b'MistOutHandoverProbe', b'MistOutJSON'):
        # The new probe starts a program of its own, so only the old version counts. It shows the URL.
        pids = {line.split(b'(', 1)[1].split(b')')[0] for line in log.splitlines()
                if b'] ' + name in line and b'Received request: * =>' in line}
        lines = [line for line in log.splitlines()
                 if b'] ' + name in line and line.split(b'(', 1)[1].split(b')')[0] in pids]
        assert len(pids) == 9, (name, 'the old program did not run every time', len(pids))
        # It only starts another program, or itself with the request, after it says so.
        started = [line for line in lines if b'Switching from' in line or b'Piped process' in line]
        assert not started, ('the old program started something', started)
    exchange(f, leaks)
    f.finish(leaks)


# Stands in for a program that knows nothing about the descriptor, and tries to read every one.
STAND_IN = r'''#!%s
import json, os, sys, time
content = {}
for fd in range(3, 256):
    try:
        content[fd] = os.pread(fd, 1 << 20, 0).hex()
    except OSError:
        pass
with open(%r + '.tmp', 'w') as out:
    json.dump({'pid': os.getpid(), 'args': sys.argv, 'env': sorted(os.environ.items()), 'content': content}, out)
os.rename(%r + '.tmp', %r)
time.sleep(4)
os.write(1, b'HTTP/1.1 415 Unsupported Media Type\r\nContent-Length: 0\r\nConnection: close\r\n\r\n')
'''


def unnamed_files(pid):
    """Returns the open files of a process that have no name any more and come from a handover."""
    if LINUX:
        links = []
        for path in Path('/proc/%d/fd' % pid).iterdir():
            with contextlib.suppress(OSError):
                links.append(os.readlink(path))
        return [link for link in links if 'deleted' in link and ('mist-request' in link or '/request' in link)]
    listed = subprocess.run(['lsof', '-nP', '-a', '-p', str(pid), '+L1'], capture_output=True, text=True).stdout
    return [line for line in listed.splitlines()[1:] if 'REG' in line]


def stand_in(f):
    """What a program without support for the descriptor can read, and who else has the file."""
    f.start_handover()
    result = f.root / 'stand-in.json'
    program = f.root / 'stand-in'
    program.write_text(STAND_IN % ((sys.executable,) + (str(result),) * 3))
    program.chmod(0o755)
    kept = f.root / 'kept'
    (f.bin / 'MistOutJSON').rename(kept)
    program.rename(f.bin / 'MistOutJSON')
    with f.connect() as connection:
        f.handler(connection)
        connection.sendall(build_request().replace(b'.probe?', b'.json?', 1))
        until(result.exists, 10, 'the stand-in did not run')
        got = json.loads(result.read_text())
        visible = found(json.dumps([got['args'], got['env']]).encode())
        assert not visible, ('the stand-in got secrets in its arguments or environment', visible)
        readable = sorted({name for content in got['content'].values() for name in found(bytes.fromhex(content))})
        print('OPEN, a program without support for the descriptor can read from it:', readable)
        # The file is open in the stand-in, and in nothing else.
        assert len(unnamed_files(got['pid'])) == 1, ('cannot see the file of the handover', unnamed_files(got['pid']))
        others = set(owned_descendants([f.process.pid])) | {f.process.pid}
        others.discard(got['pid'])
        holders = [pid for pid in others if unnamed_files(pid)]
        assert not holders, ('another process has the file', [command_of(pid)[:60] for pid in holders])
        assert read_response(connection)[0] == 415
    # A handover leaves nothing behind in the folder for temporary files.
    left = [path for path in (f.root / 'ipc').rglob('request*')]
    assert not left, left
    (f.bin / 'MistOutJSON').unlink()
    kept.rename(f.bin / 'MistOutJSON')
    leaks = set()
    exchange(f, leaks)
    f.finish(leaks)


def old_starts_new(f):
    """An old program that starts a new one. The old one puts the request in the arguments itself."""
    f.start_handover()
    replace(f.bin / 'MistOutHandoverProbe', probe, f.root, build)
    for method, body in (('GET', None), ('POST', binary_body(2000)), ('HEAD', None)):
        with f.connect() as connection:
            f.handler(connection)
            if method == 'HEAD':
                connection.sendall(build_request('HEAD'))
                assert read_response(connection, body=False)[0] == 200
            connection.sendall(build_request('GET' if method == 'HEAD' else method, body=body))
            got = report(connection)
            check_request(got, body, 'GET' if method == 'HEAD' else method)
            pid = got['pid']
            print('OPEN, the old program passed in the arguments:', found(command_of(pid)))
            # What the new program starts gets nothing, also when it hands over to another stream itself.
            leaks = set()
            f.search_child(got, leaks)
            assert not leaks, leaks
            connection.sendall(build_request(path='/' + SECRETS['path2'].decode() + '.probe', body=b''))
            got = report(connection)
            assert got['pid'] == pid and got['stream'] == SECRETS['path2'].decode(), got
            assert not found(command_of(pid)), ('the new program passed on', found(command_of(pid)))
            assert got['unnamed_files'] == 0


def media(f):
    """The media paths of the controller, and what they pass on to a connector."""
    tokens = {'': {'expire': int(time.time()) + 1000}} if 'saved' in mode else None
    f.start_handover(admin=tokens)
    base = ('127.0.0.1', f.api)

    def raw(data):
        with socket.create_connection(base, timeout=8) as connection:
            connection.sendall(data)
            return read_response(connection)

    def api(command):
        return f.request(command)

    problems = []

    def check(condition, *what):
        if not condition:
            problems.append(what)

    command = json.dumps({'addstream': {'handovermedia': {'source': 'push://'}}})
    login = b'Authorization: json ' + SECRETS['authorization'] + b'\r\n'
    for path in ('/http/unknown/x.json', '/http//crossdomain.xml', '/http/', '/http/unknown', '/http/unknown/'):
        query = '?' + urllib.parse.urlencode({'command': command})
        for data in (b'GET %s%s HTTP/1.1\r\nHost: a\r\n%s\r\n' % (path.encode(), query.encode(), login),
                     b'POST %s HTTP/1.1\r\nHost: a\r\nContent-Type: application/json\r\n%sContent-Length: %d\r\n\r\n%s'
                     % (path.encode(), login, len(command), command.encode())):
            try:
                status, head, body = raw(data)
                check(status == 404 and body and not found(head + body), path, data[:4], status, head[:60], body[:60])
            except (AssertionError, OSError) as error:
                check(False, path, data[:4], 'no reply', type(error).__name__, str(error)[:60])
    check('handovermedia' not in (api({'streams': True}).get('streams') or {}), 'a media path reached the API')
    for token in ('', 5, None):
        reply = api({'admin_http_add': {'token': token}})
        check('admin_http_token' not in reply and reply.get('error'), 'accepted the token', token, str(reply)[:150])
    check(not [key for key in (api({'admin_http_list': True}).get('admin_http') or {}) if not key] or tokens,
          'saved an empty token')

    token = 'media' + TAG
    SECRETS['media'] = token.encode()
    NEEDLES.extend(('media', form) for form in forms(token.encode()))
    assert api({'admin_http_add': {'token': token}})['admin_http_token'] == token
    leaks = set()
    path = '/http/%s/%s.probe' % (token, SECRETS['path'].decode())
    prefix = 'https://proxy.example/base'
    for spelling in ('Authorization', 'authorization', 'AUTHORIZATION', 'AuThOrIzAtIoN'):
        for method, body, chunked in (('GET', None, False), ('POST', binary_body(3000), False),
                                      ('POST', binary_body(12000), True)):
            request = build_request(method, path, body=body, chunked=chunked, extra=('X-Mst-Path: ' + prefix,))
            # Another spelling next to the first one has to go as well.
            request = request.replace(b'Authorization: Basic', spelling.encode() + b': json ' +
                                      SECRETS['authorization'] + b'\r\nauthorizatioN: Basic', 1)
            with socket.create_connection(base, timeout=10) as connection:
                for _ in range(2):
                    connection.sendall(request)
                    got = report(connection)
                    sent = base64.b64decode(got['request'])
                    head, _, received = sent.partition(b'\r\n\r\n')
                    check(b'\r\nauthorization:' not in head.lower(), 'passed on the login', spelling)
                    check(SECRETS['authorization'] not in sent, 'passed on the login value', spelling)
                    for name in ('cookie', 'proxyauth', 'custom'):
                        check(SECRETS[name] in head, 'lost', name)
                    check(('X-Mst-Path: %s/http/%s\r\n' % (prefix, token)).encode() in head + b'\r\n', 'lost the prefix', head)
                    check(received == (body or b''), 'another body', method, chunked, len(received))
                f.search(got['pid'], leaks)
                f.search_child(got, leaks)
    # A body larger than any pipe fills the pipe to the connector: the controller has to send the
    # rest when the connector has read the start, without new data from the client to wake it.
    pipe_limit = 1 << 20
    if Path('/proc/sys/fs/pipe-max-size').exists():
        pipe_limit = int(Path('/proc/sys/fs/pipe-max-size').read_text())
    body = binary_body(pipe_limit + 300000)
    with socket.create_connection(base, timeout=10) as connection:
        connection.sendall(build_request('POST', path, body=body))
        try:
            got = report(connection)
            received = base64.b64decode(got['request']).partition(b'\r\n\r\n')[2]
            check(received == body, 'another body larger than a pipe', len(received), len(body))
        except (AssertionError, OSError) as error:
            check(False, 'no reply to a body larger than a pipe', type(error).__name__, str(error)[:60])
    key = base64.b64encode(os.urandom(16)).decode()
    request = build_request(path=path, body=b'', extra=('Upgrade: websocket', 'Sec-WebSocket-Version: 13',
                                                        'Sec-WebSocket-Key: ' + key))
    request = request.replace(b'Connection: keep-alive', b'Connection: Upgrade')
    with socket.create_connection(base, timeout=10) as connection:
        connection.sendall(request)
        assert b' 101 ' in read_head(connection).split(b'\r\n')[0] + b' '
        got = json.loads(read_frame(connection))
        check(SECRETS['authorization'] not in base64.b64decode(got['request']), 'passed on the login of a WebSocket')
        f.search(got['pid'], leaks)
        connection.sendall(mask(b'through the controller'))
        assert read_frame(connection) == b'through the controller'
    # An expired token gets an answer without anything of the request in it.
    api({'admin_http_add': {'token': 'expires', 'expire': int(time.time()) + 1}})
    time.sleep(2.2)
    status, head, body = raw(b'GET /http/expires/x.probe HTTP/1.1\r\nHost: a\r\n%s\r\n' % login)
    check(status in (403, 404) and not found(head + body), 'expired token', status, head)
    assert not problems, ('%d problems' % len(problems), problems)
    f.finish(leaks)


def main():
    if mode == 'http':
        run_requests(f)
    elif mode == 'https':
        run_requests(f, tls=True)
    elif mode == 'large':
        large_requests(f)
    elif mode == 'failed-start':
        failed_start(f)
    elif mode == 'descriptor':
        descriptor_arguments(f)
    elif mode == 'stand-in':
        stand_in(f)
    elif mode in ('media', 'media-saved'):
        media(f)
    elif mode == 'media-no-lookup':
        # Every name lookup fails as unavailable and is logged (resolver_unavailable_preload.cpp). A
        # request the controller hands over has no peer address: the connector it starts may not
        # look up its placeholder host, which took seconds per request where the resolver is slow.
        lookups = Path(os.environ['MIST_TEST_RESOLVER_LOG'])
        lookups.unlink(missing_ok=True)
        started = time.monotonic()
        media(f)
        names = lookups.read_text().split() if lookups.exists() else []
        print('media paths took %.1fs; name lookups: %s' % (time.monotonic() - started, sorted(set(names))), flush=True)
        assert 'PIPE' not in names, ('a handed over request looked up its placeholder host', names.count('PIPE'))
    elif mode == 'new-starts-old':
        new_starts_old(f)
    elif mode == 'old-starts-new':
        old_starts_new(f)
    else:
        sys.exit('unknown mode ' + mode)


if mode in ('new-starts-old', 'old-starts-new') and not old_build:
    sys.exit('this mode needs the programs of an old build')
f = Handover(old_build, old_probe) if mode == 'old-starts-new' else Handover(build, probe)
success = False
try:
    main()
    print('PASS ' + mode)
    success = True
finally:
    # Directly started probes stop when their connection closes.
    f.close(failed=not success and 'HANDOVER_SHOW_LOG' in os.environ)
