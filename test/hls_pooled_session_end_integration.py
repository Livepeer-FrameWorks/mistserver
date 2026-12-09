#!/usr/bin/env python3
"""Another viewer's request on a pooled connection gets media after the last viewer's session ended.

A pooling reverse proxy sends requests of different viewers, each with its own tkn, over one
keep-alive connection. When the session of the viewer last served there has ended and the next
request on the connection belongs to another viewer, MistOutHLS must hand that request to a fresh
session and answer it with media, not with the failure of the session that ended.

The output notices a session end on its own once a second. The race in production is a request of
another viewer that arrives within that second; the preloaded helper holds the output's monotonic
clock while the session ends and the request arrives, which stretches that second for the test.
"""
from pathlib import Path
import http.client
import os
import select
import socket
import sys
import time
import urllib.parse

from controller_capacity_lifecycle_integration import Fixture


def get(conn, path):
    conn.request('GET', path, headers={'User-Agent': 'hls-pooled-session-end', 'Connection': 'keep-alive'})
    response = conn.getresponse()
    return response.status, response.read()


def first_uri(body):
    return next(line.strip() for line in body.decode().splitlines() if line.strip() and not line.startswith('#'))


def with_token(path, token):
    url = urllib.parse.urlsplit(path)
    query = [(k, v) for k, v in urllib.parse.parse_qsl(url.query, keep_blank_values=True) if k != 'tkn']
    query.append(('tkn', token))
    return urllib.parse.urlunsplit(('', '', url.path, urllib.parse.urlencode(query), ''))


def main():
    build, ffmpeg, preload = Path(sys.argv[1]).resolve(), sys.argv[2], Path(sys.argv[3]).resolve()
    fixture = Fixture(build / 'MistController', ffmpeg)
    hold = fixture.root / 'hold-clock'
    fixture.env.update(LD_PRELOAD=str(preload), MIST_TEST_CLOCK_HOLD_FILE=str(hold),
                       MIST_TEST_CLOCK_HOLD_PROGRAM='MistOutHLS')
    success = False
    conn = None
    try:
        fixture.start(media='mp4')
        # Find a segment URL on a connection of its own.
        lookup = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=60)
        path = '/hls/%s/index.m3u8?tkn=lookup' % fixture.stream
        status, playlist = get(lookup, path)
        if b'#EXT-X-STREAM-INF' in playlist:
            path = urllib.parse.urljoin(path, first_uri(playlist))
            status, playlist = get(lookup, path)
        lookup.close()
        assert status == 200 and b'#EXTM3U' in playlist and b'EXT-X-ERROR' not in playlist, ('no media playlist', status, playlist)
        segment = urllib.parse.urljoin(path, first_uri(playlist))

        # The first viewer's playlist request leaves the connection idle in the pool.
        conn = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=60)
        status, playlist = get(conn, '/hls/%s/index.m3u8?tkn=first-viewer' % fixture.stream)
        assert status == 200 and b'#EXTM3U' in playlist and b'EXT-X-ERROR' not in playlist, ('first viewer got no playlist', status, playlist)
        pooled = conn.sock

        # Hold the output within one second, then end the first viewer's session. The output's
        # loop wakes at least every two seconds, so it takes the held clock before the session ends.
        hold.touch()
        time.sleep(2.5)
        fixture.request({'stop_sessions': fixture.stream})
        time.sleep(3)
        ready, _, _ = select.select([pooled], [], [], 0)
        assert not ready or pooled.recv(1, socket.MSG_PEEK), 'the output closed the pooled connection before the next request; the clock hold did not take'

        # The second viewer's segment request on the same connection.
        conn.request('GET', with_token(segment, 'second-viewer'),
                     headers={'User-Agent': 'hls-pooled-session-end', 'Connection': 'keep-alive'})
        time.sleep(1)
        hold.unlink()
        response = conn.getresponse()
        body = response.read()
        assert conn.sock is pooled or conn.sock is None, 'the request did not use the pooled connection'
        assert b'EXT-X-ERROR' not in body, ('the second viewer got the ended session\'s failure', response.status, body[:200])
        assert response.status == 200, ('the second viewer got no media', response.status, body[:200])
        assert len(body) >= 3 * 188 and all(body[i] == 0x47 for i in (0, 188, 376)), ('the second viewer got no MPEG-TS media', body[:200])
        print('PASS another viewer\'s request on a pooled connection gets media after the last viewer\'s session ended')
        success = True
    finally:
        if conn is not None:
            conn.close()
        if hold.exists():
            hold.unlink()
        fixture.close(failed=not success)
    return 0


if __name__ == '__main__':
    sys.exit(main())
