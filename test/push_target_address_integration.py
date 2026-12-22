#!/usr/bin/env python3
"""Pushes of a stream with public_push_targets connect only to public addresses of other hosts.

A push target is checked by whoever starts the push, but MistOutRTMP and MistOutTSSRT resolve
its name again when they connect, so a name can lead them anywhere by then. Each push here names
a listener on this host: through "localhost", and through an address of one of this host's own
interfaces, which push_allowed_cidrs excepts so that only the own-address rule refuses it. The
same pushes from a stream without the setting do arrive, so the refusals are the setting's."""
from pathlib import Path
import hashlib
import json
import os
import socket
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port


def own_address():
    """An address of one of this host's own interfaces that is not loopback, if it has one."""
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.connect(('192.0.2.1', 9))
        address = probe.getsockname()[0]
    except OSError:
        return None
    finally:
        probe.close()
    return None if address.startswith('127.') or address == '0.0.0.0' else address


def api(f, command):
    """A command, sent with the login of the fixture's account where the controller asks for one."""
    def post(body):
        data = urllib.parse.urlencode({'command': json.dumps(body)}).encode()
        with urllib.request.urlopen('http://127.0.0.1:%d/api2' % f.api, data, timeout=5) as response:
            return json.load(response)
    reply = post(command)
    challenge = reply.get('authorize', {}).get('challenge')
    if not challenge:
        return reply  # The controller trusts this host (MIST_API_TRUST_LOCAL).
    md5 = lambda text: hashlib.md5(text.encode()).hexdigest()
    return post(dict(command, authorize={'username': 'pushes', 'password': md5(md5('fixture-only') + challenge)}))


def listeners(kind, hosts, port):
    out = []
    for host in hosts:
        family = socket.AF_INET6 if ':' in host else socket.AF_INET
        s = socket.socket(family, kind)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind((host, port))
        except OSError:
            s.close()
            continue
        if kind == socket.SOCK_STREAM:
            s.listen(4)
        s.setblocking(False)
        out.append(s)
    assert out, ('no listener could be opened', hosts, port)
    return out


def contacted(f, stream, scheme, host, listen_hosts, seconds):
    """Whether a push of stream to a listener on this host reaches it within seconds."""
    port = free_port()
    kind = socket.SOCK_DGRAM if scheme == 'srt' else socket.SOCK_STREAM
    socks = listeners(kind, listen_hosts, port)
    shown = '[%s]' % host if ':' in host else host
    target = '%s://%s:%d/live/key' % (scheme, shown, port) if scheme != 'srt' else 'srt://%s:%d?streamid=key' % (shown, port)
    api(f, {'push_start': {'stream': stream, 'target': target}})
    reached = False
    deadline = time.monotonic() + seconds
    while not reached and time.monotonic() < deadline:
        for s in socks:
            try:
                if kind == socket.SOCK_STREAM:
                    conn, _ = s.accept()
                    conn.close()
                else:
                    s.recvfrom(2048)
                reached = True
            except (BlockingIOError, socket.timeout):
                pass
        time.sleep(0.05)
    pushes = api(f, {'push_list': True}).get('push_list') or []
    for push in pushes:
        push_id = push[0] if isinstance(push, list) else push.get('id')
        api(f, {'push_stop': push_id})
    for s in socks:
        s.close()
    return reached


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    f = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        source = f.root / 'source.mp4'
        subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
                        'testsrc2=size=320x180:rate=24', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                        '-t', '30', '-c:v', 'libx264', '-bf', '0', '-g', '24', '-c:a', 'aac', '-movflags', '+faststart',
                        str(source)], env=f.tool_env, check=True, timeout=60)
        own = own_address()
        tenant, operator = 'tenant%d' % os.getpid(), 'operator%d' % os.getpid()
        tenant_rules = {'source': str(source), 'public_push_targets': True}
        if own:
            tenant_rules['push_allowed_cidrs'] = own + '/32'
        f.start(streams_override={tenant: tenant_rules, operator: {'source': str(source)}})
        def account():
            try:
                f.create_account('pushes')
                return True
            except OSError:
                return False
        until(account, 30, 'the controller API did not start')
        cases = [('rtmp', 'localhost', ['127.0.0.1', '::1']), ('srt', 'localhost', ['127.0.0.1', '::1']),
                 ('cmaf', 'localhost', ['127.0.0.1', '::1'])]
        if own:
            cases += [('rtmp', own, [own]), ('srt', own, [own]), ('cmaf', own, [own])]
        else:
            print('SKIP this host has no non-loopback address for the own-address cases', flush=True)
        failures = []
        for scheme, host, listen_hosts in cases:
            if contacted(f, operator, scheme, host, listen_hosts, 15):
                print('PASS a %s push without public_push_targets reaches %s' % (scheme, host), flush=True)
            else:
                failures.append('a %s push from a stream without the setting did not reach %s' % (scheme, host))
            if not contacted(f, tenant, scheme, host, listen_hosts, 8):
                print('PASS a %s push with public_push_targets does not reach this host through %s' % (scheme, host),
                      flush=True)
            else:
                failures.append('a %s push with public_push_targets reached this host through %s' % (scheme, host))
        for failure in failures:
            print('FAIL ' + failure, flush=True)
        assert not failures, failures
        success = True
    finally:
        f.close(failed=not success)


if __name__ == '__main__':
    main()
