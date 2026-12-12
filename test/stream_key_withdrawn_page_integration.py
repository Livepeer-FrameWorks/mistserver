#!/usr/bin/env python3
"""A stream started by stream key while its page is withdrawn does not run without its processes.

The controller removes a stream's configuration page when it cannot write its replacement for a
while. A stream key push gives its own source, so it used to start the stream all the same: with
built-in defaults, no processes and every original track visible. While the page is withdrawn the
stream does not start; once the page is written again the same push does.
"""
import os
from pathlib import Path
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

f = Fixture(sys.argv[1], sys.argv[2])
f.env['UDP_API'] = 'udp://127.0.0.1:0'
key = 'key%d' % os.getpid()
success = False


def page(prefix='MstSCnf'):
    folder = Path('/dev/shm') if sys.platform.startswith('linux') else Path(f.env['TMP']) / 'mist'
    return folder / (prefix + f.stream)


def active():
    return f.stream in (f.request({'active_streams': {'longform': True}}).get('active_streams') or {})


def publish(source, rtmp):
    publisher = subprocess.Popen([f.ffmpeg, '-v', 'error', '-re', '-stream_loop', '-1', '-i', str(source), '-t', '60',
                                  '-c', 'copy', '-f', 'flv', 'rtmp://127.0.0.1:%d/live/%s' % (rtmp, key)],
                                 env=f.tool_env, stdout=f.log, stderr=subprocess.STDOUT)
    f.children.append(publisher)
    return publisher


try:
    source = f.root / 'publisher.mp4'
    subprocess.run([f.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-t', '2',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '10', '-bf', '0', str(source)],
                   check=True, env=f.tool_env, timeout=60)
    rtmp = free_port()
    f.start(streams_override={f.stream: {'source': 'push://'}},
            extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': rtmp}])
    f.streams.add(f.stream)
    f.request({'streamkey_add': {key: f.stream}})
    until(page().exists, 10, 'the controller never wrote the page of the stream')

    # A directory where the new page has to go makes every write of it fail.
    blocked = page('MstNCnf')
    blocked.unlink(missing_ok=True)
    blocked.mkdir()
    (blocked / 'in-the-way').write_text('')
    try:
        f.request({'addstream': {f.stream: {'source': 'push://', 'tags': ['changed']}}})
        until(lambda: not page().exists(), 30, 'the controller never withdrew the outdated page')
        publisher = publish(source, rtmp)
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            assert not active(), 'a stream key push started the stream while its page was withdrawn'
            time.sleep(0.25)
        publisher.kill()
        publisher.wait()
        assert not page().exists(), 'the page came back, so the push was not tried while it was withdrawn'
        print('PASS a stream key push does not start a stream whose page is withdrawn', flush=True)
    finally:
        (blocked / 'in-the-way').unlink()
        blocked.rmdir()

    until(page().exists, 15, 'the controller did not write the page again')
    publish(source, rtmp)
    until(active, 20, 'the stream key push did not start the stream once its page was back')
    print('PASS the same push starts the stream once its page is written again', flush=True)
    success = True
finally:
    f.close(failed=not success)
