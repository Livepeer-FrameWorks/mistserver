#!/usr/bin/env python3
"""A source that opens a port never shares one that another program already holds.

Another program on the host holds a UDP port and allows sharing it. A source that names the same
port must not take its datagrams, and a source on a free port must open it.
"""
import contextlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, free_port, until

build = Path(sys.argv[1]).resolve()


def hold(address, port, share=True):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if share:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((address, port))
    return sock


def opened(port):
    """Whether something opened a port on the loopback address."""
    try:
        hold('127.0.0.1', port, share=False).close()
    except OSError:
        return True
    return False


@contextlib.contextmanager
def started(binary, source):
    """Runs a controller with one stream that always runs. Yields a check for its input."""
    f = Fixture(build / 'MistController', None)
    f.env['UDP_API'] = 'udp://127.0.0.1:0'
    log = f.root / 'mist.log'
    config = f.root / 'config.json'
    success = False
    try:
        config.write_text(json.dumps({
            'config': {'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': []},
            'streams': {f.stream: {'name': f.stream, 'source': source, 'always_on': True, 'debug': 4}}}))
        f.streams.add(f.stream)
        f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(log)], env=f.env,
                                     stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
        f.group = os.getpgid(f.process.pid)
        yield lambda: log.exists() and binary in log.read_text(errors='replace')
        success = True
    finally:
        f.close(failed=not success)


def opens_free_port(binary, source):
    port = free_port()
    with started(binary, source % port):
        deadline = time.monotonic() + 20
        while not opened(port) and time.monotonic() < deadline:
            time.sleep(0.1)
        return opened(port)


def keeps_datagrams(binary, source, address):
    """Whether a program keeps its datagrams while a source names its port."""
    port = free_port()
    with hold(address, port) as holder, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        holder.settimeout(0.5)
        with started(binary, source % port) as input_ran:
            until(input_ran, 20, binary + ' did not start')
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                sender.sendto(b'made up', ('127.0.0.1', port))
                try:
                    # A source that reaches the port sends nothing to it.
                    assert holder.recv(100) == b'made up'
                except socket.timeout:
                    return False
                time.sleep(0.1)
            return True


signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
failed = []
for name, url in (('MistInTS', 'tsudp://127.0.0.1:%d'),
                  ('MistInTSSRT', 'srt://127.0.0.1:%d?mode=listener'),
                  ('MistInTSRIST', 'rist://@127.0.0.1:%d')):
    if not (build / name).exists():
        print('not built: ' + name)
        continue
    if not opens_free_port(name, url):
        failed.append(name + ' does not open a free port')
    for held in ('0.0.0.0', '127.0.0.1'):
        if not keeps_datagrams(name, url, held):
            failed.append('%s takes the datagrams of a program on %s' % (name, held))
assert not failed, failed
print('PASS sources do not share ports')
