#!/usr/bin/env python3
"""Every HLS segment of a large Matroska file arrives with all frames of its playlist length.

A file of 40 Mbps at 60 frames per second in quarter-second GOPs fills a data page of 64 MiB every
twelve seconds, so a viewer that takes segments back to back needs a new page every few segments.
Shared memory here holds only a few of those pages. A segment is answered whole, or not with media
at all (503, which players retry); it never ends early as a 200 that holds a part of its frames at
the end of a page, which a player plays as a jump. The page a reader needs now takes the room of
pages nobody needs now, and file pages never fill shared memory, so that no process dies writing
to a page of it and no request is closed without an answer.

The test runs in a tmpfs on /dev/shm of MIST_TEST_SHM_MB (default 384) MiB: the one it is given
when /dev/shm is already that small, else one in its own user and mount namespace. Without either
it skips.
"""
import http.client
import json
import os
import shutil
import subprocess
import sys
import time

SHM_MB = int(os.environ.get('MIST_TEST_SHM_MB', '384'))
SECONDS = int(os.environ.get('MIST_TEST_SOURCE_SECONDS', '96'))
FPS = 60


def shm_size():
    stats = os.statvfs('/dev/shm')
    return stats.f_blocks * stats.f_frsize


if shm_size() > (SHM_MB + 32) * 1024 * 1024:
    # The CI inventory accepts this skip only with this exact reason (check_test_inventory.py).
    reason = 'SKIP: no small shared memory and no user namespace to mount one in'
    if os.environ.get('MIST_VOD_SHM_NAMESPACE') or not shutil.which('unshare'):
        print(reason)
        sys.exit(77)
    namespace = ['unshare', '--user', '--map-root-user', '--mount', '--propagation', 'private', 'sh', '-c']
    mount = 'mount -t tmpfs -o size=%dm tmpfs /dev/shm' % SHM_MB
    if subprocess.run(namespace + [mount], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
        print(reason)
        sys.exit(77)
    env = dict(os.environ, MIST_VOD_SHM_NAMESPACE='1')
    sys.exit(subprocess.run(namespace + [mount + ' && exec "$@"', 'sh', sys.executable, *sys.argv], env=env).returncode)

from controller_capacity_lifecycle_integration import Fixture, until  # noqa: E402

f = Fixture(sys.argv[1], sys.argv[2])
ffprobe = sys.argv[3]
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
        try:
            body = response.read()
        except http.client.IncompleteRead as cut:
            body = cut.partial
        return response.status, body
    finally:
        connection.close()


def entries(body):
    return [line for line in body.decode(errors='replace').splitlines() if line and not line.startswith('#')]


def frames(data):
    path = f.root / 'segment.ts'
    path.write_bytes(data)
    probe = subprocess.run([ffprobe, '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries',
                            'stream=nb_read_packets', '-of', 'json', str(path)], capture_output=True, text=True,
                           env=f.tool_env, timeout=60)
    streams = json.loads(probe.stdout or '{}').get('streams') or [{}]
    return int(streams[0].get('nb_read_packets') or 0)


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


try:
    print('shared memory: %d MiB' % (shm_size() // 1048576), flush=True)
    source = f.root / 'source.mkv'
    subprocess.run([f.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'testsrc2=size=576x324:rate=%d,noise=alls=100:allf=t' % FPS, '-f', 'lavfi', '-i',
                    'sine=frequency=440:sample_rate=48000', '-t', str(SECONDS), '-c:v', 'libx264', '-preset',
                    'ultrafast', '-pix_fmt', 'yuv420p', '-b:v', '40M', '-minrate', '40M', '-maxrate', '40M',
                    '-bufsize', '10M', '-x264-params', 'nal-hrd=cbr:keyint=15:min-keyint=15:scenecut=0', '-c:a',
                    'aac', str(source)], check=True, env=f.tool_env, timeout=600)
    print('source: %d MiB' % (source.stat().st_size // 1048576), flush=True)
    f.start(streams_override={f.stream: {'source': str(source)}})
    f.streams.add(f.stream)
    base = '/hls/%s/' % f.stream

    def playlist():
        status, body = get(base + 'index.m3u8')
        return body if status == 200 and entries(body) else None

    track = entries(until(playlist, 120, 'the HLS playlist never became available'))[0]
    status, body = get(base + track)
    assert status == 200, ('the track playlist failed', status)
    lengths = [float(line.split(':', 1)[1].split(',')[0]) for line in body.decode().splitlines()
               if line.startswith('#EXTINF:')]
    segments = entries(body)
    folder = base + track.rsplit('/', 1)[0] + '/' if '/' in track else base
    print('%d segments' % len(segments), flush=True)
    short = []
    slow = []
    closed = []
    retries = []
    for index, segment in enumerate(segments[:-1]):
        began = time.monotonic()
        while True:
            status, data = get(folder + segment)
            if status == 200 or time.monotonic() > began + 60:
                break
            assert status in (503, None), ('a segment got an answer that is neither its media nor a retry', index,
                                           status, len(data))
            if status is None:
                closed.append(index)
            retries.append((index, status, round(time.monotonic() - began, 2)))
            time.sleep(1)
        took = time.monotonic() - began
        assert status == 200, ('a segment never arrived', index, status)
        want = round(lengths[index] * FPS)
        got = frames(data)
        print('segment %d: %d bytes, %d/%d frames, %.1f s' % (index, len(data), got, want, took), flush=True)
        if got < want - 1:
            short.append((index, got, want, len(data)))
        if took > 8:
            slow.append((index, round(took, 1)))
    crashes = [line for line in log().splitlines()
               if 'SIGBUS' in line or 'Bus error' in line or 'uncleanly shut down' in line]
    print('short: %s\nclosed: %s\nslow: %s\nretries: %s' % (short, closed, slow, retries), flush=True)
    assert not crashes, ('a process died for want of shared memory', crashes[:3])
    assert not short, ('segments answered 200 lack frames of their playlist length (index, frames, wanted, bytes)',
                       short)
    # A connection closed without an answer is an output that died, as a process does that writes
    # to a page of shared memory once it is full: file pages leave room for all others.
    assert not closed, ('segment requests were closed without an answer', closed)
    # Two video pages fit in the room file pages may take: the page a segment needs takes the room
    # of pages that no reader needs now within the input's next round, not after they time out.
    assert not slow, ('segments waited for shared memory held by pages no reader needs now (index, seconds)', slow)
    print('PASS %d segments back to back each held all frames of their length' % (len(segments) - 1), flush=True)
    success = True
finally:
    if os.environ.get('MIST_TEST_SHOW_LOG'):
        print(log(), file=sys.stderr)
    elif not success:
        print('\n'.join(line for line in log().splitlines() if 'FAIL' in line or 'WARN' in line)[-12000:],
              file=sys.stderr)
    f.close(failed=not success)
