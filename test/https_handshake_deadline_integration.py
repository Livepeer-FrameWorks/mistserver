#!/usr/bin/env python3
"""A TLS client that never speaks is dropped.

Every connection to the HTTPS port gets its own process, so a client that connects and never
completes a TLS handshake must not hold that process: the connector drops it once the handshake
deadline (Socket::tlsHandshakeTimeout, 10 seconds) has passed. That goes for a client that sends
nothing, and for one that stops halfway through its ClientHello. A client that waits a few seconds
before it speaks TLS is still served.
"""
import socket
import ssl
import subprocess
import sys
import time
from pathlib import Path
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

DEADLINE = 10
MARGIN = 5

build = Path(sys.argv[1]).resolve()
f = Fixture(build / 'MistController', None)
https_port = free_port()
success = False


def certificate():
    directory = f.root / 'cert'
    directory.mkdir()
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1', '-subj', '/CN=localhost',
                    '-keyout', str(directory / 'privkey.pem'), '-out', str(directory / 'fullchain.pem')],
                   check=True, capture_output=True, timeout=60)
    return directory


def client_context():
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    return context


def fetch(delay=0):
    """Fetches /crossdomain.xml over TLS, after waiting delay seconds on the open connection."""
    with socket.create_connection(('127.0.0.1', https_port), timeout=10) as raw:
        time.sleep(delay)
        with client_context().wrap_socket(raw, server_hostname='localhost') as tls:
            tls.sendall(b'GET /crossdomain.xml HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
            reply = b''
            while b'</cross-domain-policy>' not in reply:
                data = tls.recv(65536)
                if not data:
                    break
                reply += data
    return reply


def serves():
    try:
        return b'cross-domain-policy' in fetch()
    except OSError:
        return False


def seconds_until_dropped(first_bytes):
    """Connects, sends first_bytes and nothing more, and returns how long the connector kept the
    connection open, or None if it was still open after the deadline and its margin."""
    with socket.create_connection(('127.0.0.1', https_port), timeout=DEADLINE + MARGIN) as raw:
        started = time.monotonic()
        if first_bytes:
            raw.sendall(first_bytes)
        try:
            while raw.recv(65536):
                pass
        except socket.timeout:
            return None
        except ConnectionResetError:
            pass
        return time.monotonic() - started


def partial_client_hello():
    """The first bytes of a real ClientHello: a TLS record header that announces more than follows."""
    incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
    tls = client_context().wrap_bio(incoming, outgoing, server_hostname='localhost')
    try:
        tls.do_handshake()
    except ssl.SSLWantReadError:
        pass
    hello = outgoing.read()
    assert len(hello) > 20 and hello[0] == 0x16, ('not a TLS handshake record', hello[:8])
    return hello[:20]


try:
    cert = certificate()
    f.start(extra_protocols=[{'connector': 'HTTPS', 'interface': '127.0.0.1', 'port': https_port,
                              'cert': str(cert / 'fullchain.pem'), 'key': str(cert / 'privkey.pem')}])
    until(serves, 30, 'the HTTPS connector did not serve a request')

    took = seconds_until_dropped(b'')
    assert took is not None, 'a TLS client that never speaks was still connected after %d seconds' % (DEADLINE + MARGIN)
    assert took >= DEADLINE - 1, ('a silent TLS client was dropped before the handshake deadline', took)
    print('PASS a TLS client that never speaks is dropped after %.1f s' % took, flush=True)

    took = seconds_until_dropped(partial_client_hello())
    assert took is not None, ('a TLS client that stops halfway through its ClientHello was still connected after %d seconds'
                              % (DEADLINE + MARGIN))
    print('PASS a TLS client that stops in its ClientHello is dropped after %.1f s' % took, flush=True)

    assert b'cross-domain-policy' in fetch(delay=3), 'a TLS client that waits 3 seconds before it speaks was not served'
    print('PASS a TLS client that waits before it speaks is served', flush=True)
    success = True
finally:
    f.close(failed=not success)
