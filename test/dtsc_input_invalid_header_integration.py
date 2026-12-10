#!/usr/bin/env python3
"""A DTSC source that sends bytes that are no DTSC packet ends the input at once.

MistInDTSC used to skip such bytes without reading them, so it met them again on every next read
and logged a warning for each, as fast as it could, until the source closed the connection. Here
the source keeps the connection open after the invalid bytes: the input has to close it and stop,
having logged at most a few lines about it. A header that announces a packet of nearly 4 GiB ends
the input the same way, instead of making it allocate that much."""
from pathlib import Path
import os
import socket
import sys
import threading
import time
import urllib.request
from controller_capacity_lifecycle_integration import Fixture

build = Path(sys.argv[1]).resolve()
failures = []


def serve(reply, label):
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('127.0.0.1', 0))
    server.listen(1)
    server.settimeout(15)
    f = Fixture(build / 'MistController', None)
    f.env['UDP_API'] = 'udp://127.0.0.1:0'
    stream = 'dtscinvalid%d' % os.getpid()
    closed = False
    text = ''
    try:
        f.start(streams_override={stream: {'source': 'dtsc://127.0.0.1:%d/source' % server.getsockname()[1]}})
        # A viewer's request starts the input.
        viewer = threading.Thread(target=lambda: request(f, stream), daemon=True)
        viewer.start()
        try:
            connection, _ = server.accept()
        except socket.timeout:
            failures.append('%s: the input did not connect' % label)
            return
        connection.settimeout(0.5)
        time.sleep(0.5)
        connection.sendall(reply)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not closed:
            try:
                closed = connection.recv(65536) == b''
            except socket.timeout:
                pass
            except ConnectionResetError:
                closed = True
        connection.close()
        time.sleep(1)
        path = f.root / 'mist.log'
        text = path.read_text(errors='replace') if path.exists() else ''
    finally:
        server.close()
        f.close(failed=False)
    unhandled = text.count('Unhandled DTSC packet type')
    invalid = text.count('Invalid DTSC packet header') + text.count('Invalid DTSC Packet header')
    if not closed:
        failures.append('%s: the input kept the connection open' % label)
    if unhandled > 2 or invalid > 4:
        failures.append('%s: the input logged %d unhandled packet and %d invalid header lines' % (label, unhandled, invalid))
    if closed and unhandled <= 2 and invalid <= 4:
        print('PASS %s: the input closed the connection after %d invalid header lines' % (label, invalid), flush=True)


def request(f, stream):
    try:
        urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (f.http, stream), timeout=10).read()
    except OSError:
        pass


serve(b'HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n', 'bytes that are no DTSC')
serve(b'DTP2\xff\xff\xff\xf0', 'a packet of nearly 4 GiB')
for failure in failures:
    print('FAIL ' + failure, flush=True)
sys.exit(1 if failures else 0)
