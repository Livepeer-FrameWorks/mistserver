#!/usr/bin/env python3
"""A file stream in 64 MiB of shared memory serves segments far apart without its input dying.

Each data page of a file holds up to twenty seconds of it, about 30 MiB at 12 Mbps. Segments from
the start, the middle and the end of the file, asked for back to back, need three pages at once,
more than 64 MiB of shared memory holds. A page used to be created sparse and written as the input
read it: once shared memory ran out the input died with SIGBUS halfway through a page and its
readers got nothing. Each page has to take its memory when it is created, so a load that does not
fit fails cleanly, the segment is answered 503, and a later request loads it once the pages before
it were dropped. Every segment must arrive whole, and no input may die.

The test runs in a tmpfs of 64 MiB on /dev/shm: the one it is given when /dev/shm is already that
small, else one in its own user and mount namespace. Without either it skips.
"""
import http.client
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time


def shm_size():
    stats = os.statvfs('/dev/shm')
    return stats.f_blocks * stats.f_frsize


if shm_size() > 96 * 1024 * 1024:
    # The CI inventory accepts this skip only with this exact reason (check_test_inventory.py).
    reason = 'SKIP: no 64 MiB shared memory and no user namespace to mount one in'
    if os.environ.get('MIST_VOD_SHM_NAMESPACE') or not shutil.which('unshare'):
        print(reason)
        sys.exit(77)
    namespace = ['unshare', '--user', '--map-root-user', '--mount', '--propagation', 'private', 'sh', '-c']
    mount = 'mount -t tmpfs -o size=64m tmpfs /dev/shm'
    if subprocess.run(namespace + [mount], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        print(reason)
        sys.exit(77)
    env = dict(os.environ, MIST_VOD_SHM_NAMESPACE='1')
    sys.exit(subprocess.run(namespace + [mount + ' && exec "$@"', 'sh', sys.executable, *sys.argv], env=env).returncode)

from controller_capacity_lifecycle_integration import Fixture, until  # noqa: E402

f = Fixture(sys.argv[1], sys.argv[2])
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False


def get(path, timeout=60):
    connection = http.client.HTTPConnection('127.0.0.1', f.http, timeout=timeout)
    try:
        connection.request('GET', path)
        try:
            response = connection.getresponse()
        except http.client.RemoteDisconnected:
            return None, b''
        except TimeoutError:
            raise AssertionError(('a segment got no answer within %d s' % timeout, path)) from None
        try:
            body = response.read()
        except http.client.IncompleteRead as cut:
            body = cut.partial
        return response.status, body
    finally:
        connection.close()


def lines(body):
    return [line for line in body.decode(errors='replace').splitlines() if line and not line.startswith('#')]


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


try:
    print('shared memory: %d MiB' % (shm_size() // 1048576), flush=True)
    source = f.root / 'source.mp4'
    subprocess.run([f.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'testsrc2=size=640x360:rate=25,noise=alls=60:allf=t+u', '-t', '60', '-c:v', 'libx264', '-preset',
                    'ultrafast', '-b:v', '12M', '-maxrate', '12M', '-bufsize', '24M', '-g', '50', '-bf', '0',
                    '-movflags', '+faststart', str(source)], check=True, env=f.tool_env, timeout=300)
    print('source: %d MiB' % (source.stat().st_size // 1048576), flush=True)
    f.start(streams_override={f.stream: {'source': str(source)}})
    f.streams.add(f.stream)
    base = '/hls/%s/' % f.stream

    def playlist():
        status, body = get(base + 'index.m3u8')
        return body if status == 200 and lines(body) else None

    track = lines(until(playlist, 60, 'the HLS playlist never became available'))[0]
    status, body = get(base + track)
    assert status == 200, ('the track playlist failed', status)
    segments = lines(body)
    folder = base + track.rsplit('/', 1)[0] + '/' if '/' in track else base
    wanted = [segments[0], segments[len(segments) // 2], segments[-2]]
    answers = {}
    deadline = time.monotonic() + 150
    while len(answers) < len(wanted) and time.monotonic() < deadline:
        for segment in wanted:
            if segment in answers:
                continue
            status, body = get(folder + segment)
            print('%s: %s, %d bytes' % (segment, status, len(body)), flush=True)
            if status == 200 and len(body) > 1000000:
                answers[segment] = len(body)
            elif status not in (503, None):
                raise AssertionError(('a segment got an answer that is neither its media nor a retry', segment, status,
                                      len(body)))
        if len(answers) < len(wanted):
            time.sleep(2)
    crashes = [line for line in log().splitlines()
               if 'SIGBUS' in line or 'Bus error' in line or 'uncleanly shut down' in line]
    assert not crashes, ('an input died for want of shared memory', crashes[:3])
    assert len(answers) == len(wanted), ('not every segment arrived', wanted, answers)
    print('PASS three segments far apart arrived whole in 64 MiB of shared memory: %s' % answers, flush=True)
    success = True
finally:
    if not success:
        print('\n'.join(line for line in log().splitlines() if 'FAIL' in line or 'WARN' in line)[-8000:],
              file=sys.stderr)
    f.close(failed=not success)
