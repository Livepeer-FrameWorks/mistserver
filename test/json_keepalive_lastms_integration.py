#!/usr/bin/env python3
"""Each json_<stream>.js request on a kept-alive connection describes the live stream as it is now.

A player polls the stream info over one keep-alive connection. While the live stream advances,
every answer's lastms is the track's current one. When the stream's buffer ends (its publisher
left) and a new publisher starts the stream again, the next answer on the same connection is the
new buffer's, with the lastms a fresh connection reads, instead of nothing at all: an answer
without a length, which leaves the client waiting for a body that never comes.
"""
from pathlib import Path
import http.client
import json
import subprocess
import sys
import time

from controller_capacity_lifecycle_integration import Fixture, until


def get(conn, path):
    conn.request('GET', path, headers={'User-Agent': 'json-keepalive-lastms', 'Connection': 'keep-alive'})
    response = conn.getresponse()
    return response.status, response.read()


def lastms(body):
    info = json.loads(body)
    tracks = info.get('meta', {}).get('tracks', {}) if isinstance(info, dict) else {}
    return {name: track['lastms'] for name, track in tracks.items()}


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    fixture = Fixture(build / 'MistController', ffmpeg)
    stream = fixture.stream
    path = '/json_%s.js' % stream
    success = False
    conn = None

    def publish(seconds):
        publisher = subprocess.Popen([ffmpeg, '-hide_banner', '-loglevel', 'error', '-re', '-f', 'lavfi', '-i',
                                      'testsrc2=size=320x180:rate=25', '-f', 'lavfi', '-i',
                                      'sine=frequency=440:sample_rate=48000', '-t', str(seconds), '-c:v', 'libx264',
                                      '-preset', 'ultrafast', '-g', '25', '-bf', '0', '-c:a', 'aac', '-f', 'matroska',
                                      '-live', '1', '-method', 'PUT',
                                      'http://127.0.0.1:%d/%s.mkv' % (fixture.http, stream)],
                                     env=fixture.tool_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        fixture.children.append(publisher)
        return publisher

    def fresh():
        probe = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=10)
        try:
            status, body = get(probe, path)
        finally:
            probe.close()
        return lastms(body) if status == 200 else {}

    def described(minimum):
        def check():
            now = fresh()
            return len(now) >= 2 and min(now.values()) > minimum
        return check

    try:
        fixture.start(streams_override={stream: {'name': stream, 'source': 'push://'}})
        publisher = publish(9)
        until(described(2000), 30, 'the live stream was never described with its tracks')

        # While the stream advances, the kept connection reads it as it is now.
        conn = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=10)
        status, body = get(conn, path)
        assert status == 200, ('first request failed', status, body[:200])
        first = lastms(body)
        kept = conn.sock
        time.sleep(3)
        status, body = get(conn, path)
        assert conn.sock is kept, 'the second request did not use the kept-alive connection'
        second = lastms(body)
        print('first request %s, same connection 3 s later %s' % (first, second))
        for name, ms in first.items():
            assert second.get(name, 0) >= ms + 2000, ('track %s: lastms %d on the kept-alive connection 3 s after %d' %
                                                      (name, second.get(name, 0), ms))

        # The publisher leaves and the buffer ends; another one starts the stream again.
        publisher.wait(timeout=30)
        until(lambda: not fresh(), 30, 'the stream did not end after its publisher left')
        status, body = get(conn, path)
        print('kept-alive connection after the stream ended: %d %s' % (status, body[:100]))
        publish(30)
        until(described(3000), 30, 'the restarted stream was never described with its tracks')
        try:
            status, body = get(conn, path)
        except (OSError, http.client.HTTPException) as err:
            raise AssertionError('the kept-alive connection gave no complete answer after the stream restarted: %r' % err)
        assert conn.sock is kept, 'the request after the restart did not use the kept-alive connection'
        after = lastms(body)
        now = fresh()
        print('after the restart: kept-alive connection %s, fresh connection %s' % (after, now))
        assert status == 200 and after, ('the kept-alive connection did not describe the restarted stream', status, body[:200])
        for name, ms in now.items():
            assert name in after and abs(ms - after[name]) < 1500, (
                'track %s: lastms %s on the kept-alive connection, %d on a fresh one' % (name, after.get(name), ms))
        print('PASS a kept-alive json_<stream>.js connection reports the live stream\'s current lastms, also across a restart')
        success = True
    finally:
        if conn is not None:
            conn.close()
        fixture.close(failed=not success)
    return 0


if __name__ == '__main__':
    sys.exit(main())
