#!/usr/bin/env python3
"""An srt:// source read through srt-live-transmit follows the source address rules.

MistInTS reads an srt:// source by running srt-live-transmit, which resolves and connects by
itself. A source that names this host by its literal address still reaches it. A name that
resolves to this host (here 127.1, which is no literal address but resolves to 127.0.0.1) does
not, as it does not for the SRT input that connects in-process."""
from pathlib import Path
import os
import shutil
import socket
import subprocess
import sys
import time

build = Path(sys.argv[1]).resolve()
if not shutil.which('srt-live-transmit'):
    print('SKIP srt-live-transmit is not installed')
    sys.exit(77)


def datagrams(host):
    """How many datagrams MistInTS sends, through srt-live-transmit, to a local UDP port it is given as host."""
    listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    listener.bind(('127.0.0.1', 0))
    listener.settimeout(0.2)
    source = 'srt://%s:%d' % (host, listener.getsockname()[1])
    process = subprocess.Popen([str(build / 'MistInTS'), '-s', 'srtaddress%d' % os.getpid(), source],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    count, deadline = 0, time.monotonic() + 6
    while time.monotonic() < deadline:
        try:
            listener.recvfrom(2048)
            count += 1
        except socket.timeout:
            pass
    process.terminate()
    try:
        process.wait(timeout=15)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
    listener.close()
    return count


literal = datagrams('127.0.0.1')
assert literal, 'a source that names this host by its literal address no longer reaches it'
print('PASS a literal local source is read (%d datagrams)' % literal, flush=True)
named = datagrams('127.1')
assert not named, ('a name that resolves to this host made srt-live-transmit contact it', named)
print('PASS a name that resolves to this host is not contacted', flush=True)
