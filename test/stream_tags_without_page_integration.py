#!/usr/bin/env python3
"""A stream that starts while its configuration page is missing still has its configured tags.

The controller removes a stream's page when it cannot write its replacement, and a stream key push
starts its stream all the same. The controller applies the configured tags when the stream becomes
active; tag filters of triggers and automatic pushes match on them. They come from the controller's
own configuration, so a missing page cannot take them away for that run.
"""
import os
from pathlib import Path
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

TAG = 'configured-tag'

f = Fixture(sys.argv[1], sys.argv[2])
f.env['UDP_API'] = 'udp://127.0.0.1:0'
key = 'key%d' % os.getpid()
success = False


def page():
    folder = Path('/dev/shm') if sys.platform.startswith('linux') else Path(f.env['TMP']) / 'mist'
    return folder / ('MstSCnf' + f.stream)


try:
    source = f.root / 'publisher.mp4'
    subprocess.run([f.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-t', '2',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '10', '-bf', '0', str(source)],
                   check=True, env=f.tool_env, timeout=60)
    rtmp = free_port()
    f.start(streams_override={f.stream: {'source': 'push://', 'tags': [TAG]}},
            extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': rtmp}])
    f.streams.add(f.stream)
    f.request({'streamkey_add': {key: f.stream}})
    until(page().exists, 10, 'the controller never wrote the page of the stream')
    page().unlink()
    publisher = subprocess.Popen([f.ffmpeg, '-v', 'error', '-re', '-stream_loop', '-1', '-i', str(source), '-t', '30',
                                  '-c', 'copy', '-f', 'flv', 'rtmp://127.0.0.1:%d/live/%s' % (rtmp, key)],
                                 env=f.tool_env, stdout=f.log, stderr=subprocess.STDOUT)
    f.children.append(publisher)
    until(lambda: f.stream in (f.request({'active_streams': {'longform': True}}).get('active_streams') or {}), 20,
          'the stream key push never made the stream active')
    assert not page().exists(), 'the page came back, so this run did not start without it'
    tags = until(lambda: f.request({'stream_tags': [f.stream]}).get('stream_tags', {}).get(f.stream) or None, 5,
                 'the stream has no tags')
    assert TAG in tags, ('the configured tag was not applied to a stream that started without its page', tags)
    print('PASS a stream that started without its page has its configured tags:', tags, flush=True)
    success = True
finally:
    f.close(failed=not success)
