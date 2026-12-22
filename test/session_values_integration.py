#!/usr/bin/env python3
"""The values of a viewer reach its session unchanged, and only its session.

A real caller starts real sessions, and trigger handlers record what the sessions pass on and decide
who may watch. Arguments of a session, which every user can list, hold none of the values. Its
environment, which its own user and root can read, does. Nothing else gets them: not the caller,
its other children, the logs, or a trigger handler and its children outside the payload. Every
value here is made up, and failures never print them.

usage: session_values_integration.py MODE BUILD_DIR PROBE [OLD_BUILD_DIR OLD_PROBE]

"values" checks one build. "compare" and "running" need an older version, like v0.3.44: they check
that every combination of versions lets in the same viewers with the same data as that version.
"""
import base64
import copy
import hashlib
import hmac
import http.server
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.request
import controller_capacity_lifecycle_integration as lifecycle
from controller_capacity_lifecycle_integration import Fixture, until


def process_table():
    """Like that of the fixture, but arguments can have bytes that are not text."""
    rows = subprocess.check_output(['ps', '-axo', 'pid=,ppid=,pgid=,stat=,command=']).decode(errors='replace')
    return {int(parts[0]): (int(parts[1]), int(parts[2]), parts[3], parts[4])
            for line in rows.split('\n') if len(parts := line.split(None, 4)) == 5 and parts[0].isdigit()
            and parts[1].isdigit() and parts[2].isdigit()}


if not Path('/proc/self/stat').exists():
    lifecycle.process_table = process_table
mode = sys.argv[1]
build, probe = (Path(arg).resolve() for arg in sys.argv[2:4])
old_build, old_probe = (Path(arg).resolve() for arg in sys.argv[4:6]) if len(sys.argv) > 5 else (None, None)
LINUX = Path('/proc/self/environ').exists()
TAG = os.urandom(5).hex()
# Every value that has to stay private has this in it.
MARK = 'mark' + TAG
INHERITED = 'inherited' + TAG
MARKS = [MARK.encode(), MARK.encode().hex().encode()] + [
    base64.b64encode(b'\0' * pad + MARK.encode())[(pad * 8 + 5) // 6:(pad + len(MARK)) * 8 // 6] for pad in range(3)]
SESSION_ID = re.compile(rb'\b[IOU]?[0-9a-f]{64}\b')
NAMES = ('STREAM', 'IP', 'TKN', 'PROTOCOL', 'REQURL', 'ORIGIN', 'REFERER', 'REQUESTED_STREAM', 'USER_AGENT')
KEY = hashlib.sha256(b'made up key ' + TAG.encode()).digest()

# The handlers and this test share these rules. Without a rule that applies, viewers are let in, so
# a session that starts without a value that a rule needs lets in somebody it should not.
RULES = r'''
def allowed(payload):
    lines = payload.split(b'\n')
    stream, host, token, protocol = (lines + [b''] * 4)[:4]
    if b'needtoken' in stream and b'good' not in token: return False
    if b'needboth' in stream and not (b'good' in token and host.endswith(b'192.0.2.7')): return False
    if b'needall' in stream and not (b'good' in token and host.endswith(b'192.0.2.7') and protocol == b'GOODPROTO'):
        return False
    if b'denyempty' in stream and not token: return False
    return not (b'deny' in token or b'denystream' in stream or host.endswith(b'192.0.2.66') or protocol == b'DENYPROTO')
'''
exec(RULES)

HANDLER = '''#!%s
import json, os, subprocess, sys
payload = sys.stdin.buffer.read()
%s
child = subprocess.run([sys.executable, '-c', 'import json, os; print(json.dumps(sorted(os.environ.items())))'],
                       capture_output=True, text=True).stdout if b'leaks' in payload.split(b'\\n')[0] else ''
record = json.dumps({'args': sys.argv, 'env': sorted(os.environ.items()), 'child': child})
name = os.path.join(%r, str(os.getpid()) + '.json')
with open(name + '.tmp', 'w') as out:
    out.write(record)
os.rename(name + '.tmp', name)
print('true' if sys.argv[1] != 'USER_NEW' or allowed(payload) else 'false', end='')
'''


def b64url(data):
    return base64.urlsafe_b64encode(data).rstrip(b'=').decode()


def jwt(claims, key=KEY):
    signed = b64url(json.dumps({'alg': 'HS256', 'typ': 'JWT', 'kid': 'made-up'}).encode()) + '.' + b64url(
        json.dumps(claims).encode())
    return (signed + '.' + b64url(hmac.new(key, signed.encode(), hashlib.sha256).digest())).encode()


class Case:
    def __init__(self, name, session_mode=14, kind='viewer', ip='192.0.2.7', stream=None, token=None, protocol=None,
                 url=None, origin=b'', referer=b'', requested=b'', agent=b''):
        self.name, self.mode, self.kind, self.ip = name, session_mode, kind, ip
        base = (name + TAG).encode()
        self.stream = base if stream is None else stream
        self.token = b'tkn-' + MARK.encode() + base if token is None else token
        self.protocol = {'input': b'INPUT:Probe', 'output': b'OUTPUT:Probe', 'unspecified': b'HTTP'}.get(
            kind, b'Probe') if protocol is None else protocol
        self.url = b'http://a.example/' + base + b'?tkn=' + MARK.encode() + b'&a=b' if url is None else url
        self.origin, self.referer, self.requested, self.agent = origin, referer, requested, agent

    def line(self):
        values = (self.stream, self.token, self.protocol, self.url, self.origin, self.referer, self.requested,
                  self.agent)
        return '\t'.join([str(self.mode), self.kind, self.ip] + [value.hex() for value in values])

    def environment(self):
        return {'TKN': self.token, 'REQURL': self.url, 'PROTOCOL': self.protocol, 'STREAM': self.stream,
                'ORIGIN': self.origin, 'REFERER': self.referer, 'REQUESTED_STREAM': self.requested,
                'USER_AGENT': self.agent}


def cases():
    """Returns batches of cases. A batch has one mode, and its sessions start at the same time."""
    site = ('https://' + MARK + '.example').encode()
    batches = [[Case('mode%d%s' % (number, kind), number, kind, ip='192.0.2.%d' % (10 + number),
                     stream=('mode%d%s%s' % (number, kind, TAG)).encode(), protocol=prefix,
                     origin=site if number % 2 else b'', referer=site + b'/page?q=' + MARK.encode())
                for kind, prefix in (('viewer', b'P%d' % number), ('input', b'INPUT:P%d' % number),
                                     ('output', b'OUTPUT:P%d' % number), ('unspecified', b'HTTP'))]
               for number in range(16)]
    values = {'spaces': b'  two  spaces ', 'dash': b'--tkn', 'dash2': b'-t', 'equals': b'a=b==c=', 'quotes': b'"\'`$x\\',
              'unicode': 'naïve-日本'.encode(), 'invalid': b'\xff\xfe\x80z', 'newline': b'one\ntwo', 'file': b'@/etc/hosts',
              'number': b'007', 'bool': b'false', 'null': b'null', 'json': b'{"a":[1,2]}', 'percent': b'%41%n%s'}
    values['large'] = b'L' * 60000
    for session_mode in (14, 15, 0):
        # Mode 0 gives every viewer of a site the same session, so the site tells these apart.
        batches.append([Case('value%d%s' % (session_mode, name), session_mode, token=value + MARK.encode(),
                             url=b'http://a.example/?' + value + MARK.encode(),
                             origin=('https://%s%d.%s.example' % (name, session_mode, MARK)).encode(),
                             referer=value + MARK.encode(), requested=b'alias' + name.encode(),
                             agent=b'agent' + value + MARK.encode())
                        for name, value in values.items()])
    # One viewer with every value and one without any, in both orders, started by the same program.
    full = dict(origin=site, referer=site + b'/', requested=b'alias', url=b'http://a.example/?secret=' + MARK.encode(),
                agent=b'Mozilla/5.0 ' + MARK.encode())
    for order in (1, -1):
        batches.append([Case('full%d' % order, **full)])
        batches.append([Case('none%d' % order, ip='::', token=b'', protocol=b'', url=b'')][::order])
        batches.append([Case('again%d' % order, **full),
                        Case('empty%d' % order, token=b'', url=b'', ip='192.0.2.9')][::order])
    rules = [Case('rule-allow-needtoken', token=b'good' + MARK.encode()), Case('rule-missing-needtoken', token=b''),
             Case('rule-wrong-needtoken'), Case('rule-denyempty', token=b''), Case('rule-token', token=b'deny' + MARK.encode()),
             Case('rule-ip', ip='192.0.2.66'), Case('rule-protocol', protocol=b'DENYPROTO'), Case('rule-denystream'),
             Case('rule-needboth', token=b'good' + MARK.encode()),
             Case('rule-needboth-ip', token=b'good' + MARK.encode(), ip='192.0.2.8'),
             Case('rule-needall', token=b'good' + MARK.encode(), protocol=b'GOODPROTO'),
             Case('rule-needall-protocol', token=b'good' + MARK.encode()), Case('leaks', **full)]
    # A valid token decides by itself. Every other one is left to the trigger, whose rule denies it.
    stream = ('jwt-needtoken' + TAG)
    claims = {'sub': stream, 'exp': 4102444800, 'note': MARK}
    tokens = {'valid': jwt(claims), 'forged': jwt(claims, b'another key'), 'expired': jwt(dict(claims, exp=1)),
              'ip': jwt(dict(claims, ipa='192.0.2.8')), 'ip-valid': jwt(dict(claims, ipa='192.0.2.7')),
              'subject': jwt(dict(claims, sub='other'))}
    rules += [Case('jwt-' + name, token=token, stream=stream.encode()) for name, token in tokens.items()]
    batches.append(rules)
    # The whole system limits are smaller than this on every platform.
    batches.append([Case('toolong', token=b'T' * 2000000 + MARK.encode())])
    batches.append([Case('toolongurl', url=b'U' * 2000000 + MARK.encode())])
    return batches


def private(data):
    return any(mark in data for mark in MARKS)


def command_of(pid):
    """Returns the arguments of a process, or nothing when it does not run any more."""
    if LINUX:
        try:
            return Path('/proc/%d/cmdline' % pid).read_bytes()
        except (FileNotFoundError, ProcessLookupError):
            return b''
    return subprocess.run(['ps', '-ww', '-o', 'command=', '-p', str(pid)], capture_output=True).stdout


def environment_of(pid):
    """Returns the environment of a process. On macOS it comes after the arguments, which are left out."""
    if LINUX:
        return Path('/proc/%d/environ' % pid).read_bytes()
    both = subprocess.run(['ps', '-Eww', '-o', 'command=', '-p', str(pid)], capture_output=True).stdout
    return both.replace(command_of(pid).strip(), b'', 1)


class Recorder(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        payload = self.rfile.read(int(self.headers['Content-Length']))
        name = self.headers['X-Trigger']
        with self.server.lock:
            self.server.payloads.append((name, payload))
        answer = b'false' if name == 'USER_NEW' and not allowed(payload) else b'true'
        self.send_response(200)
        self.send_header('Content-Length', str(len(answer)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(answer)

    def log_message(self, *_):
        pass


class Sessions(Fixture):
    """The sessions, and the controller that they need, of one build. The caller can be of another."""

    def __init__(self, caller_probe, caller_build, session_build):
        super().__init__(session_build / 'MistController', None)
        self.env.update(UDP_API='udp://127.0.0.1:0', MIST_ALLOWED_COMMANDS='*', MIST_API_TRUST_LOCAL='1')
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.handled = self.root / 'handled'
        self.handled.mkdir()
        for name in ('MistController', 'MistSession', 'MistUtilNuke', 'MistUtilLog'):
            shutil.copy2(session_build / name, self.bin / name)
        self.libraries(self.bin, session_build)
        self.use_probe(caller_probe, caller_build)
        self.controller = str(self.bin / 'MistController')
        handler = self.root / 'handler'
        handler.write_text(HANDLER % (sys.executable, RULES, str(self.handled)))
        handler.chmod(0o755)
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Recorder)
        self.server.lock, self.server.payloads = threading.Lock(), []
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        triggers = {name: [{'handler': 'http://127.0.0.1:%d/' % self.server.server_port, 'sync': True, 'streams': []},
                           {'handler': str(handler), 'sync': True, 'streams': []}] for name in ('USER_NEW', 'USER_END')}
        path = self.root / 'config.json'
        path.write_text(json.dumps({'config': {
            'controller': {'interface': '127.0.0.1', 'port': self.api, 'username': None}, 'debug': 10,
            'protocols': [], 'triggers': triggers}, 'streams': {}}))
        self.process = subprocess.Popen([self.controller, '-c', str(path), '-L', str(self.root / 'mist.log'), '-g', '10'],
                                        env=self.env, stdin=subprocess.DEVNULL, stdout=self.log,
                                        stderr=subprocess.STDOUT, start_new_session=True)
        self.group = os.getpgid(self.process.pid)
        log = self.root / 'mist.log'
        until(lambda: log.exists() and 'Controller started' in log.read_text(errors='replace'), 30,
              'the controller did not start')
        time.sleep(2)
        reply = self.request({'addjwks': [[{'kty': 'oct', 'kid': 'made-up', 'alg': 'HS256', 'k': b64url(KEY)},
                                           {'input': True, 'output': True, 'admin': False}]]})
        assert 'authorize' in reply, 'the controller did not accept the key'
        time.sleep(1)

    def libraries(self, directory, source):
        for name in ('lib', 'subprojects'):
            if (source / name).is_dir():
                link = directory / (name + '.new')
                link.symlink_to(source / name)
                os.replace(link, directory / name)

    def use_probe(self, source, source_build):
        # The probe looks for the libraries of its build one level up.
        self.libraries(self.root, source_build)
        shutil.copy2(source, self.bin / 'probe.new')
        os.replace(self.bin / 'probe.new', self.bin / 'SessionProbe')

    def caller(self):
        # What the caller was started with must never replace a value of a viewer, even an empty one.
        env = dict(self.env, UNRELATED_PROGRAM='' if mode == 'idle' else sys.executable, SESSION_UNRELATED=INHERITED,
                   **{'SESSION_' + name: INHERITED for name in NAMES})
        self.caller_log = (self.root / 'caller.log').open('ab')
        child = subprocess.Popen([str(self.bin / 'SessionProbe')], env=env, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=self.caller_log, text=True)
        self.children.append(child)
        return child

    def finish(self, failed):
        self.server.shutdown()
        self.server.server_close()
        self.close(failed=failed and 'SESSION_SHOW_LOG' in os.environ)


def join(caller, batch):
    """Joins the sessions of a batch at once. Returns their results, and that of the caller."""
    caller.stdin.write('\n'.join([case.line() for case in batch]) + '\n\n')
    caller.stdin.flush()
    results = []
    for _ in batch:
        identity, let_in, failed = caller.stdout.readline().split()
        results.append((identity, let_in == '1', failed == '1'))
    return results, caller.stdout.readline().split()


def session_pids(f):
    """Returns the running sessions of a fixture, by ID."""
    listed = subprocess.run(['ps', '-axww', '-o', 'pid=,command='], capture_output=True).stdout
    path = str(f.bin / 'MistSession').encode()
    found = {}
    for line in listed.splitlines():
        pid, _, command = line.strip().partition(b' ')
        identity = SESSION_ID.search(command)
        if path in command and identity:
            found[identity.group().decode()] = int(pid)
    return found


def run(caller_probe, caller_build, session_build, strict):
    """Runs every case. Returns what happened, and the problems with privacy."""
    problems = set()
    f = Sessions(caller_probe, caller_build, session_build)
    success = False
    try:
        caller = f.caller()
        outcome, ids = {}, {}
        for batch in cases():
            results, process = join(caller, batch)
            if process[:4] != ['process', '0', '1', '1']:
                problems.add(('the environment of the caller changed', process[1], process[3]))
            for pid in map(int, process[4:]):
                if pid <= 1 or b'time.sleep(60)' not in command_of(pid):
                    problems.add(('an unrelated program did not run', batch[0].name))
                elif private(command_of(pid) + environment_of(pid)):
                    problems.add(('an unrelated program got a value', batch[0].name))
            running = session_pids(f)
            for case, (identity, let_in, failed) in zip(batch, results):
                outcome[case.name] = {'id': identity, 'allowed': let_in, 'failed': failed}
                ids[identity] = case.name
                if case.name.startswith('toolong'):
                    if let_in or identity in running:
                        problems.add(('a session started without a value', case.name))
                    continue
                pid = running.get(identity)
                if pid is None:
                    problems.add(('the session does not run', case.name))
                    continue
                command, environment = command_of(pid), environment_of(pid)
                # Nothing but the ID and the debug level.
                if private(command) or b' --' in command.replace(b'\0', b' ').replace(b' --debug ', b' '):
                    problems.add(('a value is in the arguments of the session', case.kind, case.mode if 'mode' in case.name else 0))
                if INHERITED.encode() in environment.replace(b'SESSION_UNRELATED=' + INHERITED.encode(), b''):
                    problems.add(('the session got a value that its caller was started with', case.kind, case.mode))
                if strict and LINUX:
                    given = dict(item.split(b'=', 1) for item in environment.split(b'\0') if item.startswith(b'SESSION_'))
                    for name, value in case.environment().items():
                        if given.get(b'SESSION_' + name.encode()) != value:
                            problems.add(('another value in the environment of the session', case.name, name))
                elif strict and MARK.encode() in case.token and len(case.token) < 1000 and not private(environment):
                    # ps can leave out the end of a long environment.
                    problems.add(('the environment of the session does not have the value', case.name))
        # Repeat the decision of sessions that were let in, and those that were not.
        running = session_pids(f)
        repeated = [name for name in outcome if name.startswith(('rule-', 'jwt-', 'value14', 'full'))]
        for name in repeated:
            if outcome[name]['id'] in running:
                os.kill(running[outcome[name]['id']], signal.SIGUSR1)
        time.sleep(4)
        with f.server.lock:
            payloads = list(f.server.payloads)
        # The sessions end some time after their connections, and then say what they did.
        caller.stdin.write('end\n')
        caller.stdin.close()
        caller.wait(timeout=20)
        let_in = {value['id'] for value in outcome.values() if value['allowed']}
        until(lambda: not (set(session_pids(f)) & let_in), 60, 'the sessions did not end')
        time.sleep(1)
        with f.server.lock:
            ends = [entry for entry in f.server.payloads if entry[0] == 'USER_END']
        for name, payload in [entry for entry in payloads if entry[0] == 'USER_NEW'] + ends:
            found = SESSION_ID.findall(payload)
            case = ids.get(found[-1].decode()) if found else None
            if case is None:
                problems.add(('a trigger for an unknown session', name))
                continue
            if name == 'USER_END':
                # How long the session took and which time it counted differ between runs.
                lines = payload.split(b'\n')
                payload = b'\n'.join(lines[:-12] + [lines[-12]] + [lines[-11], lines[-10], lines[-9], lines[-1]])
            outcome[case].setdefault(name, []).append(payload)
        records = [json.loads(path.read_text()) for path in f.handled.glob('*.json')]
        if len(records) < len(payloads) or not any(record['child'] for record in records):
            problems.add(('not every trigger program ran', len(records), len(payloads)))
        for record in records:
            names = [name for name, _ in record['env'] + json.loads(record['child'] or '[]')]
            if private(json.dumps([record['args'], record['env'], record['child']]).encode()):
                problems.add(('a trigger program or its child got a value', ''))
            if any(name.startswith('SESSION_') for name in names):
                problems.add(('a trigger program or its child got a SESSION_ variable', ''))
        logs = b''.join(path.read_bytes() for path in f.root.glob('*.log'))
        for message in (b'Starting a new session', b'Generating session id based on', b'Piped process'):
            if message not in logs:
                problems.add(('the logs do not have the messages of the highest level', message.decode()))
        for path in f.root.glob('*.log'):
            for line in path.read_bytes().splitlines():
                if private(line):
                    problems.add(('a value is in a log', path.name, (re.findall(rb'[a-z_]+\.cpp:\d+', line) or [b'?'])[-1].decode()))
        success = True
        return outcome, problems
    finally:
        f.finish(not success)


def without_agent(payload):
    """A USER_NEW payload of this version as versions before the User-Agent line write it. The
    User-Agent is the last line."""
    return payload[:-1].rpartition(b'\n')[0] + b'\n'


def one_line(value):
    """A value as a payload of this version has it: without what would end its line or the payload."""
    return value.replace(b'\r', b'').replace(b'\n', b'').replace(b'\0', b'')


def expected(outcome, agent=True):
    """Checks the outcome of one build against what was sent. Versions before the User-Agent line
    pass agent=False; they also write line breaks in the other values as they are."""
    problems = []
    field = one_line if agent else (lambda value: value)
    for batch in cases():
        for case in batch:
            got = outcome[case.name]
            if case.name.startswith('toolong'):
                if got['allowed'] or not got['failed'] or got.get('USER_NEW'):
                    problems.append((case.name, 'a session without a value was not refused at once'))
                continue
            viewer = case.kind == 'viewer'
            decides = viewer and case.name not in ('jwt-valid', 'jwt-ip-valid')
            payloads = got.get('USER_NEW', [])
            if bool(payloads) != decides:
                problems.append((case.name, 'USER_NEW ran %d times' % len(payloads)))
            for payload in payloads:
                # Every line drops line breaks, so a value cannot add or shift lines.
                tail = b'\n'.join([field(case.token), field(case.protocol), field(case.url), got['id'].encode(), b'false',
                                   field(case.origin), field(case.referer)] + ([field(case.agent)] if agent else []) + [b''])
                if not payload.startswith(case.stream + b'\n') or not payload.endswith(b'\n' + tail):
                    problems.append((case.name, 'another USER_NEW payload'))
            if payloads and got['allowed'] != allowed(payloads[0]):
                problems.append((case.name, 'another decision than the trigger made'))
            if case.name.startswith(('rule-', 'jwt-')) and got['allowed'] != (case.name in (
                    'rule-allow-needtoken', 'rule-needboth', 'rule-needall', 'jwt-valid', 'jwt-ip-valid')):
                problems.append((case.name, 'allowed' if got['allowed'] else 'denied'))
            # Sessions with another answer, or that ended before this, do not say what they did yet.
            for payload in got.get('USER_END', []):
                if not payload.startswith(field(case.token) + b'\n') or not payload.endswith(b'\n' + got['id'].encode()):
                    problems.append((case.name, 'another USER_END payload'))
            if viewer and got['allowed'] and len(got.get('USER_END', [])) != 1:
                problems.append((case.name, 'USER_END ran %d times' % len(got.get('USER_END', []))))
            if not viewer and (payloads or got.get('USER_END')):
                problems.append((case.name, 'a trigger ran for something that is not a viewer'))
    return problems


def describe(difference):
    """Names what differs, never the values."""
    case, a, b = difference
    return case, sorted(name for name in set(a) | set(b) if a.get(name) != b.get(name))


def running_update():
    """A session that runs during an update keeps deciding for the connections that join it."""
    f = Sessions(old_probe, old_build, old_build)
    success = False
    try:
        case = Case('during', stream=('during-needtoken' + TAG).encode(), token=b'good' + MARK.encode())
        denied = Case('denied', stream=('denied-needtoken' + TAG).encode())
        first = f.caller()
        (one, two), _ = join(first, [case, denied])
        assert one[1] and not two[1], ('the old version decided otherwise', one[1], two[1])
        pid = session_pids(f)[one[0]]
        decisions = len(f.server.payloads)
        shutil.copy2(build / 'MistSession', f.bin / 'session.new')
        f.libraries(f.bin, build)
        os.replace(f.bin / 'session.new', f.bin / 'MistSession')
        f.use_probe(probe, build)
        second = f.caller()
        fresh = Case('fresh', stream=('fresh-needtoken' + TAG).encode(), token=b'')
        (again, refused, new), _ = join(second, [case, denied, fresh])
        assert again[0] == one[0] and again[1], 'a connection did not join the running session'
        assert refused[0] == two[0] and not refused[1], 'the new version let in a viewer that was refused'
        assert not new[1], 'the new version let in a viewer without a token'
        assert session_pids(f)[one[0]] == pid, 'the running session was replaced'
        assert len(f.server.payloads) == decisions + 1, 'the running sessions decided again'
        os.kill(pid, signal.SIGUSR1)
        until(lambda: len(f.server.payloads) == decisions + 2, 10, 'the running session did not decide again')
        assert f.server.payloads[-1][1].startswith(case.stream + b'\n')
        print('OPEN, arguments of the session that an old program started still have a value:', private(command_of(pid)))
        for caller in (first, second):
            caller.stdin.write('end\n')
            caller.stdin.close()
            caller.wait(timeout=20)
        success = True
    finally:
        f.finish(not success)


def idle_rejoin():
    f = Sessions(probe, build, build)
    success = False
    try:
        caller = f.caller()
        viewer = Case('idle')
        denied = Case('refused', token=b'deny')
        assert join(caller, [viewer])[0][0][1], 'first request was refused'
        caller.stdin.write('idle\n')
        caller.stdin.flush()
        result = caller.stdout.readline().split()
        assert result == ['closed', '1'], ('viewer refused during idle session teardown', result)
        for _ in range(2):
            assert join(caller, [denied])[0][0][1:] == (False, False), 'denied viewer got in'
        with f.server.lock:
            tokens = [data.split(b'\n')[2] for event, data in f.server.payloads if event == 'USER_NEW']
        assert tokens.count(viewer.token) == 2, 'new session bypassed admission'
        assert tokens.count(denied.token) == 1, 'cached refusal was retried'
        caller.stdin.write('end\n')
        caller.stdin.flush()
        assert caller.wait(timeout=20) == 0
        success = True
    finally:
        f.finish(not success)


def main():
    if mode == 'values':
        outcome, problems = run(probe, build, build, strict=True)
        problems = sorted(map(str, problems)) + [str(problem) for problem in expected(outcome)]
        assert not problems, ('%d problems' % len(problems), problems)
    elif mode == 'compare':
        reference, _ = run(old_probe, old_build, old_build, strict=False)
        wrong = expected(reference, agent=False)
        assert not wrong, ('the old version does something else than this test expects', wrong)
        for name, versions, strict in (('new starts new', (probe, build, build), True),
                                       ('new starts old', (probe, build, old_build), False),
                                       ('old starts new', (old_probe, old_build, build), False)):
            outcome, problems = run(*versions, strict=strict)
            old = copy.deepcopy(reference)
            for case in outcome:
                for which in (outcome[case], old[case]):
                    # A refusal that nobody sees can differ in how long it took to be noticed.
                    which.setdefault('USER_NEW', [])
            if versions[2] == build:
                # Sessions of the old version write no User-Agent line; the values mode checks it.
                for case in outcome:
                    outcome[case]['USER_NEW'] = [without_agent(payload) for payload in outcome[case]['USER_NEW']]
                # Those of the old version write line breaks in a value as they are; the values mode checks that too.
                for case in outcome:
                    if case.endswith('newline'):
                        for which in (outcome[case], old[case]):
                            which['USER_NEW'], which['USER_END'] = [], []
            different = [describe((case, outcome[case], old[case])) for case in old
                         if outcome[case] != old[case]]
            assert not different, (name, 'differs from the old version', different)
            kinds = sorted({problem[0] for problem in problems})
            print('%s: %d sessions have the same ID, decision and payloads as with the old version' % (name, len(outcome)))
            print('  privacy:', kinds or 'nothing was exposed')
            assert name != 'new starts new' or not problems, sorted(map(str, problems))
            assert name == 'old starts new' or 'a value is in the arguments of the session' not in kinds, name
    elif mode == 'idle':
        idle_rejoin()
    elif mode == 'running':
        running_update()
    else:
        sys.exit('unknown mode ' + mode)


if mode in ('compare', 'running') and not old_build:
    sys.exit('this mode needs the programs of an older version')
main()
print('PASS ' + mode)
