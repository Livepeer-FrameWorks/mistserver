#!/usr/bin/env python3
"""An idle pooled HLS connection does not count as additional viewing time."""
import http.client
import http.server
import os
from pathlib import Path
import shutil
import sys
import threading
import time
import urllib.parse

from controller_capacity_lifecycle_integration import Fixture


class EndRecorder(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def do_POST(self):
        payload = self.rfile.read(int(self.headers['Content-Length'])).split(b'\n')
        if self.headers.get('X-Trigger') == 'USER_END':
            # Keep only numeric counters; the other trigger fields are not needed by this test.
            self.server.ends.append({'duration': int(payload[4]), 'up': int(payload[5]), 'down': int(payload[6])})
        self.send_response(200)
        self.send_header('Content-Length', '4')
        self.end_headers()
        self.wfile.write(b'true')


def get(conn, path):
    conn.request('GET', path, headers={'User-Agent': 'hls-idle-accounting', 'Connection': 'keep-alive'})
    response = conn.getresponse()
    body = response.read()
    if response.status != 200:
        if os.environ.get('MIST_ACCOUNTING_DIAGNOSTICS'):
            diagnostic = Path(os.environ['MIST_ACCOUNTING_DIAGNOSTICS'])
            diagnostic.mkdir(parents=True, exist_ok=True, mode=0o700)
            target = diagnostic / 'first-failed-response.bin'
            target.write_bytes(body)
            target.chmod(0o600)
        raise AssertionError('HLS fixture response status=%d' % response.status)
    assert conn.sock is not None, 'fixture closed its connection instead of keeping it alive'
    return body


def first_uri(body):
    return next(line.strip() for line in body.decode().splitlines() if line.strip() and not line.startswith('#'))


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    fixture = Fixture(build / 'MistController', ffmpeg)
    recorder = http.server.ThreadingHTTPServer(('127.0.0.1', 0), EndRecorder)
    recorder.ends = []
    thread = threading.Thread(target=recorder.serve_forever, daemon=True)
    thread.start()
    conn = None
    try:
        fixture.start(media='mp4', triggers_override={'USER_END': [{
            'handler': 'http://127.0.0.1:%d/end' % recorder.server_address[1],
            'sync': True, 'streams': [fixture.stream]}]})
        conn = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=30)
        playlist_path = '/hls/%s/index.m3u8' % fixture.stream
        playlist = get(conn, playlist_path)
        if b'#EXT-X-STREAM-INF' in playlist:
            playlist_path = urllib.parse.urljoin(playlist_path, first_uri(playlist))
            playlist = get(conn, playlist_path)
        assert b'#EXTM3U' in playlist and b'EXT-X-ERROR' not in playlist, 'fixture returned no playable media playlist'
        segment_path = urllib.parse.urljoin(playlist_path, first_uri(playlist))
        connection = conn.sock
        observed = []
        for attempt in range(3):
            if attempt:
                time.sleep(2)
            media = get(conn, segment_path)
            assert len(media) >= 3 * 188 and all(media[i] == 0x47 for i in (0, 188, 376)), 'fixture returned no MPEG-TS media'
            assert conn.sock is connection, 'viewing changed the pooled connection'
            observed.append(time.monotonic())
        watched = observed[-1] - observed[0]
        # A proxy can keep its upstream socket open after its viewer has left. This idle span
        # exceeds the existing 30-second accounting allowance without reaching HTTP's 60s timeout.
        idle_until = time.monotonic() + 35
        while time.monotonic() < idle_until:
            time.sleep(max(0, min(0.1, idle_until - time.monotonic())))
        conn.close()
        conn = None
        deadline = time.monotonic() + 30
        while not recorder.ends and time.monotonic() < deadline:
            time.sleep(0.1)
        assert len(recorder.ends) == 1, 'expected exactly one final viewer event, received %d' % len(recorder.ends)
        end = recorder.ends[0]
        print('watch_seconds=%.3f idle_socket_seconds=35 final_duration_seconds=%d final_up_bytes=%d' %
              (watched, end['duration'], end['up']))
        assert watched - 2 <= end['duration'] <= watched + 30, (
            'idle keep-alive time was billed as viewing: duration=%ds observed=%.3fs allowance=30s' %
            (end['duration'], watched))
        assert end['up'] > 0, 'final viewer event lost its byte counters'
        print('PASS an idle pooled HLS connection adds no billable viewing beyond the existing allowance')
    finally:
        if conn is not None:
            conn.close()
        try:
            if os.environ.get('MIST_ACCOUNTING_DIAGNOSTICS'):
                diagnostic = Path(os.environ['MIST_ACCOUNTING_DIAGNOSTICS'])
                diagnostic.mkdir(parents=True, exist_ok=True, mode=0o700)
                for log in fixture.root.glob('*.log'):
                    target = diagnostic / log.name
                    shutil.copyfile(log, target)
                    target.chmod(0o600)
            # Keep the trigger receiver available until every fixture process has stopped.
            # Fixture logs may contain request details; report only counters and assertions.
            fixture.close(failed=False)
        finally:
            recorder.shutdown()
            recorder.server_close()
            thread.join()
    return 0


if __name__ == '__main__':
    sys.exit(main())
