#!/usr/bin/env python3
"""Non-DTSC bytes on the DTSC port are logged once with the peer address, not as a failure.

Edges pull streams from each other over DTSC, so anything else that connects to that port, such as
a scanner or an HTTP client, is not a fault of the edge: it is closed with one line that names the
peer, so the sender can be found. A peer that spoke DTSC first and then sends bytes that are not
DTSC is still a failure, and that failure names the peer too, as is one that announces a packet
larger than DTSC::maxPacketSize.
"""
import socket
import struct
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

f = Fixture(sys.argv[1], None)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
dtsc = free_port()
success = False


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def ping():
    body = b'\xe0' + struct.pack('>H', 3) + b'cmd' + b'\x02' + struct.pack('>I', 4) + b'ping' + b'\x00\x00\xee'
    return b'DTCM' + struct.pack('>I', len(body)) + body


def session(*messages):
    """Sends each message on one connection, then waits until the connector closes it. Returns the
    log lines of DTSC connectors that this connection added."""
    before = len(log().splitlines())
    with socket.create_connection(('127.0.0.1', dtsc), timeout=10) as connection:
        for message in messages:
            connection.sendall(message)
            time.sleep(0.5)
        while connection.recv(65536):
            pass
    until(lambda: any('MistOutDTSC' in line and 'exit reason' in line for line in log().splitlines()[before:]), 10,
          'the DTSC connector did not log how the connection ended')
    time.sleep(1)
    return [line for line in log().splitlines()[before:] if 'MistOutDTSC' in line]


try:
    f.start(extra_protocols=[{'connector': 'DTSC', 'interface': '127.0.0.1', 'port': dtsc}])

    lines = session(b'GET / HTTP/1.1\r\nHost: edge\r\n\r\n')
    failures = [line for line in lines if 'FAIL' in line or 'unclean' in line]
    assert not failures, ('bytes that are not DTSC were logged as a failure', lines)
    # The reason is logged when it is set; the generic shutdown line repeats it.
    reasons = [line for line in lines if 'Logging' in line and 'exit reason' in line]
    assert len(reasons) == 1 and '127.0.0.1' in reasons[0], (
        'bytes that are not DTSC must give one reason that names the peer', lines)
    print('PASS non-DTSC bytes give one reason:', reasons[0], flush=True)

    lines = session(ping(), b'GET / HTTP/1.1\r\nHost: edge\r\n\r\n')
    failures = [line for line in lines if 'FAIL' in line and '127.0.0.1' in line]
    assert failures, ('a DTSC peer that sends invalid bytes must fail with its address', lines)
    print('PASS a DTSC peer that sends invalid bytes fails with its address:', failures[0], flush=True)

    # A packet larger than any DTSC packet is refused at its header, not buffered until it is complete.
    lines = session(ping(), b'DTCM\xff\xff\xff\xf0')
    failures = [line for line in lines if 'FAIL' in line and 'larger than' in line and '127.0.0.1' in line]
    assert failures, ('a DTSC peer that announces a 4 GiB packet must fail at once with its address', lines)
    print('PASS a DTSC peer that announces a 4 GiB packet fails with its address:', failures[0], flush=True)
    success = True
finally:
    f.close(failed=not success)
