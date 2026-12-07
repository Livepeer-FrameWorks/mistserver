#!/usr/bin/env python3
"""An HLS segment of a file whose media cannot be loaded answers 503, not an empty 200.

The input of a file stream loads its media in data pages when a viewer asks for them. When a page
cannot be loaded, because the input died or takes longer than the output waits, a segment must not
be answered with a 200 and no media, or a closed connection: a player skips such a segment or
gives up. It must get a 503 that it retries. The input is paused here, so the page of a segment far into the file never
arrives; once the input runs again the same segment plays.
"""
import contextlib
import http.client
import os
from pathlib import Path
import signal
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, fixture_inputs, until

SECONDS = 150

f = Fixture(sys.argv[1], sys.argv[2])
f.env['UDP_API'] = 'udp://127.0.0.1:0'
paused = []
success = False


def get(path, timeout=10):
    """Returns the status and body of a GET; a body cut short counts as what arrived."""
    connection = http.client.HTTPConnection('127.0.0.1', f.http, timeout=timeout)
    try:
        connection.request('GET', path)
        try:
            response = connection.getresponse()
        except http.client.RemoteDisconnected:
            return None, b''
        try:
            body = response.read()
        except http.client.IncompleteRead as cut:
            body = cut.partial
        return response.status, body
    finally:
        connection.close()


def lines(body):
    return [line for line in body.decode(errors='replace').splitlines() if line and not line.startswith('#')]


def inputs():
    found = []
    for pid in fixture_inputs(f.env):
        with contextlib.suppress(OSError):
            if b'MistInMP4' in Path('/proc/%d/cmdline' % pid).read_bytes():
                found.append(pid)
    return found


try:
    source = f.root / 'source.mp4'
    # A low bitrate file pages every minute, so the end of the file is on a page of its own.
    subprocess.run([f.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10', '-t',
                    str(SECONDS), '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '20', '-bf', '0',
                    '-movflags', '+faststart', str(source)], check=True, env=f.tool_env, timeout=120)
    f.start(streams_override={f.stream: {'source': str(source)}})
    f.streams.add(f.stream)
    base = '/hls/%s/' % f.stream

    def playlist():
        status, body = get(base + 'index.m3u8')
        return body if status == 200 and lines(body) else None

    track = lines(until(playlist, 30, 'the HLS playlist never became available'))[0]
    status, body = get(base + track)
    assert status == 200, ('the track playlist failed', status, body[:200])
    segments = lines(body)
    assert len(segments) > 10, ('expected a segment per keyframe interval', segments)
    folder = base + track.rsplit('/', 1)[0] + '/' if '/' in track else base
    status, body = get(folder + segments[0], 30)
    assert status == 200 and body, ('the first segment does not play', status, len(body))

    paused = inputs()
    assert paused, 'the input of the file stream is not running'
    for pid in paused:
        os.kill(pid, signal.SIGSTOP)
    late = folder + segments[-3]
    status, body = get(late, 60)
    assert status == 503, ('a segment whose media cannot be loaded must answer 503', status, len(body))
    print('PASS a segment whose media cannot be loaded answers 503', flush=True)

    for pid in paused:
        os.kill(pid, signal.SIGCONT)
    paused = []
    status, body = get(late, 60)
    assert status == 200 and body, ('the segment must play once its media can be loaded', status, len(body))
    print('PASS the same segment plays once its media can be loaded (%d bytes)' % len(body), flush=True)
    success = True
finally:
    for pid in paused:
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, signal.SIGCONT)
    f.close(failed=not success)
