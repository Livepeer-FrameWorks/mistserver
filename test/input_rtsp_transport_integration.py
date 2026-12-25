#!/usr/bin/env python3
"""An RTSP source whose server refuses TCP is read over UDP, with every track of it."""
from pathlib import Path
import os
import socket
import sys
import threading
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until
from rtsp_udp_server import serve_udp_only

fixture = Fixture(Path(sys.argv[1]).resolve() / 'MistController', None)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
rtcp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rtcp.bind(('127.0.0.1', 0))
rtcp.settimeout(20)
server, requests = serve_udp_only(socket.AF_INET, '127.0.0.1', 'rtsp://127.0.0.1/a/', rtcp.getsockname()[1], tracks=2)
success = False
try:
    name = 'rtsptransport%d' % os.getpid()
    streams = {name: {'source': 'rtsp://127.0.0.1:%d/a' % server.getsockname()[1]}}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    def ask():
        try:
            urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, name), timeout=20).read()
        except OSError:
            pass
    threading.Thread(target=ask, daemon=True).start()
    until(lambda: any(method == 'PLAY' for method, _, _ in requests), 20,
          ('the source was not played after its server refused TCP', requests))
    setups = [request[1:] for request in requests[:[r[0] for r in requests].index('PLAY')] if request[0] == 'SETUP']
    assert setups == [('track1', 'TCP'), ('track1', 'UDP'), ('track2', 'UDP')], setups
    print('PASS every track is set up over UDP', flush=True)
    rtcp.recvfrom(2048)
    print('PASS the server gets receiver reports', flush=True)
    success = True
finally:
    fixture.close(failed=not success)
    server.close()
    rtcp.close()
