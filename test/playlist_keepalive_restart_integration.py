#!/usr/bin/env python3
"""Players that poll HLS and DASH playlists over one kept-alive connection get a complete answer to
every request while the live stream restarts, and afterwards the answer a new connection gets.

Each playlist (HLS master and media, CMAF HLS master and media, CMAF DASH) is polled twice a
second on its own kept-alive connection, as a player does. When the publisher leaves and the
stream is offline, every answer still ends where its length says (an error answer included), so
the player can retry instead of waiting on a body that never comes. A new publisher starts the
stream again some seconds after its buffer ended; each connection then answers as a new connection
does: with the restarted stream's playlist, or with the same complete error where the playlist it
asks for names tracks that the restarted stream does not have. It does not answer from the
metadata it read before the restart for as long as the player keeps the connection. The server may
close a connection whose session ended; the player then opens a new one.
"""
from pathlib import Path
import http.client
import json
import socket
import subprocess
import sys
import threading
import time
import urllib.parse

from controller_capacity_lifecycle_integration import Fixture, until

# A request on a connection that read the ended buffer may wait for its successor as long as a
# request on a new connection waits for an offline stream to start; an answer without a length
# never ends.
ANSWER_SECONDS = 20
SERVE_SECONDS = 15


def serves(path, status, body):
    if status != 200:
        return False
    text = body.decode(errors='replace')
    if path.endswith('.mpd'):
        return '<MPD' in text and '<Representation' in text
    return text.startswith('#EXTM3U') and ('#EXT-X-STREAM-INF' in text or '#EXTINF' in text)


class Poller(threading.Thread):
    def __init__(self, port, path):
        super().__init__(daemon=True)
        self.port, self.path = port, path
        self.conn = None
        self.reconnects = 0
        self.unended = None
        self.answers = []  # (time, status, whether it served the playlist, connection number)
        self.stopping = threading.Event()

    def get(self):
        if self.conn is None:
            self.conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=ANSWER_SECONDS)
        try:
            self.conn.request('GET', self.path, headers={'User-Agent': 'playlist-keepalive', 'Connection': 'keep-alive'})
            response = self.conn.getresponse()
            return response.status, response.read()
        except socket.timeout:
            self.unended = time.strftime('%H:%M:%S')
            self.conn.close()
            self.conn = None
            return None, b''
        except (ConnectionError, http.client.RemoteDisconnected, http.client.BadStatusLine):
            # The server closed the connection: a player opens a new one.
            self.conn.close()
            self.conn = None
            self.reconnects += 1
            return None, b''

    def run(self):
        while not self.stopping.is_set() and self.unended is None:
            status, body = self.get()
            self.answers.append((time.time(), status, serves(self.path, status, body), self.reconnects))
            time.sleep(0.5)
        if self.conn is not None:
            self.conn.close()

    def served_since(self, since):
        return any(at >= since and served for at, _, served, _ in self.answers)

    def answered_since(self, since, answer):
        return any(at >= since and (status, served) == answer for at, status, served, _ in self.answers)


def first_uri(body, base):
    for line in body.decode(errors='replace').splitlines():
        if line and not line.startswith('#'):
            return urllib.parse.urljoin(base, line.strip())
    raise AssertionError('%s lists no playlist: %r' % (base, body[:300]))


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    fixture = Fixture(build / 'MistController', ffmpeg)
    stream = fixture.stream
    success = False
    pollers = []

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

    def fresh(path):
        probe = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=ANSWER_SECONDS)
        try:
            probe.request('GET', path, headers={'User-Agent': 'playlist-keepalive'})
            response = probe.getresponse()
            return response.status, response.read()
        except socket.timeout:
            raise AssertionError('%s: the answer on a new connection did not end within %d s' % (path, ANSWER_SECONDS))
        finally:
            probe.close()

    def tracks():
        status, body = fresh('/json_%s.js' % stream)
        return json.loads(body).get('meta', {}).get('tracks', {}) if status == 200 else {}

    def live(minimum):
        def check():
            now = tracks()
            return len(now) >= 2 and min(t['lastms'] for t in now.values()) > minimum
        return check

    try:
        fixture.start(streams_override={stream: {'name': stream, 'source': 'push://'}},
                      extra_protocols=[{'connector': 'CMAF'}])
        publisher = publish(10)
        until(live(5000), 30, 'the live stream never had 5 s of media')

        hls = '/hls/%s/index.m3u8' % stream
        cmaf = '/cmaf/%s/index.m3u8' % stream
        paths = [hls, first_uri(fresh(hls)[1], hls), cmaf, first_uri(fresh(cmaf)[1], cmaf), '/cmaf/%s/index.mpd' % stream]
        pollers = [Poller(fixture.http, path) for path in paths]
        for poller in pollers:
            poller.start()
        until(lambda: all(poller.served_since(0) for poller in pollers), 10, 'a live playlist was not served')

        # The publisher leaves; a new publisher starts the stream again once a request that arrived
        # after its buffer ended stopped waiting for a successor (about 10 s), while the players
        # keep polling.
        publisher.wait(timeout=30)
        until(lambda: not tracks(), 30, 'the stream did not end after its publisher left')
        time.sleep(12)
        publish(40)
        until(live(3000), 30, 'the restarted stream never had 3 s of media')
        restarted = time.time()
        expected = {}
        for path in paths:
            status, body = fresh(path)
            expected[path] = (status, serves(path, status, body))
        print('a new connection after the restart gets %s' % expected)
        until(lambda: all(poller.answered_since(restarted, expected[poller.path]) or poller.unended
                          for poller in pollers), SERVE_SECONDS + 5,
              'not every kept-alive connection answered as a new connection does after the restart')
        for poller in pollers:
            poller.stopping.set()
        for poller in pollers:
            poller.join(ANSWER_SECONDS + 5)
        for poller in pollers:
            statuses = sorted(set(str(status) for _, status, _, _ in poller.answers))
            print('%s: answers %s, %d reconnects' % (poller.path, ', '.join(statuses), poller.reconnects))
            assert poller.unended is None, ('%s: an answer on the kept-alive connection did not end within %d s (%s)' %
                                            (poller.path, ANSWER_SECONDS, poller.unended))
        print('PASS kept-alive playlist connections get complete answers through a live stream restart')
        success = True
    except AssertionError:
        for poller in pollers:
            poller.stopping.set()
            last = poller.answers[-6:]
            print('%s: unended %s, %d reconnects, last answers %s' %
                  (poller.path, poller.unended, poller.reconnects,
                   [(time.strftime('%H:%M:%S', time.localtime(at)), status, served) for at, status, served, _ in last]))
        raise
    finally:
        fixture.close(failed=not success)
    return 0


if __name__ == '__main__':
    sys.exit(main())
