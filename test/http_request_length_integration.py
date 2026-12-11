#!/usr/bin/env python3
"""The HTTP connector reads a request to its length and no further.

Mode "pipelined": two GET requests sent in one write are two requests, and both are answered; the
second is not taken as the body of the first.
Mode "body": a GET request with a Content-Length whose body arrives in a later packet is answered
once that body is in.
"""
import socket
import sys
import time
from controller_capacity_lifecycle_integration import Fixture

mode, controller = sys.argv[1], sys.argv[2]
f = Fixture(controller, None)
success = False

REQUEST = b'GET /crossdomain.xml HTTP/1.1\r\nHost: localhost\r\n%s\r\n'


def responses(connection, wanted, seconds=10):
    """Reads from connection until wanted complete answers came in, or seconds passed. Returns the count."""
    connection.settimeout(0.5)
    received = b''
    deadline = time.monotonic() + seconds
    while received.count(b'</cross-domain-policy>') < wanted and time.monotonic() < deadline:
        try:
            data = connection.recv(65536)
        except socket.timeout:
            continue
        if not data:
            break
        received += data
    return received.count(b'</cross-domain-policy>')


try:
    f.start()
    with socket.create_connection(('127.0.0.1', f.http), timeout=10) as connection:
        if mode == 'pipelined':
            connection.sendall(REQUEST % b'' + REQUEST % b'')
            answered = responses(connection, 2)
            assert answered == 2, ('two GET requests in one write were not both answered', answered)
            print('PASS two GET requests in one write are both answered', flush=True)
        else:
            connection.sendall(REQUEST % b'Content-Length: 5\r\n')
            time.sleep(1)
            connection.sendall(b'hello')
            answered = responses(connection, 1)
            assert answered == 1, 'a GET request whose body came in a second packet was not answered'
            # The connection still takes requests afterwards.
            connection.sendall(REQUEST % b'')
            assert responses(connection, 1) == 1, 'the connection took no request after the one with a body'
            print('PASS a GET request whose body comes in a second packet is answered', flush=True)
    success = True
finally:
    f.close(failed=not success)
