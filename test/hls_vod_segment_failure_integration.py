#!/usr/bin/env python3
"""A VOD HLS segment that fails while the input indexes it never moves the other segments.

DVR chapter manifests restart the media timestamps at every EXT-X-DISCONTINUITY and place each
segment by its EXT-X-PROGRAM-DATE-TIME, so every segment has its own time offset.

held     The source holds the first download of a middle segment past the downloader's data
         timeout, then serves it. The input downloads the segment again, so its index and its
         playback agree: played back, every segment sits at its playlist position.
skipped  A middle segment of a local manifest cannot be read. The index leaves a gap at its
         position: the header stores no offset for it and every other segment keeps its own."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import struct
import subprocess
import sys
import threading
import time
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg, probe, mode = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4]
SEGMENTS, FAILED, SECONDS, FPS = 6, 2, 2, 10
# Ascending media timestamp bases: an offset taken from another segment moves a segment by whole
# minutes, below zero for a segment that takes the offset of one after it.
BASE = [(i + 1) * 100 for i in range(SEGMENTS)]


def make_segments(media, env):
    for i in range(SEGMENTS):
        subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i',
                        'testsrc2=size=160x90:rate=%d:duration=%d' % (FPS, SECONDS), '-f', 'lavfi', '-i',
                        'sine=frequency=440:sample_rate=48000:duration=%d' % SECONDS, '-c:v', 'libx264', '-preset',
                        'ultrafast', '-g', str(FPS * SECONDS), '-bf', '0', '-pix_fmt', 'yuv420p', '-c:a', 'aac',
                        '-output_ts_offset', str(BASE[i]), '-f', 'mpegts', str(media / ('s%d.ts' % i))],
                       env=env, check=True, timeout=60)


def playlist(names):
    body = '#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%d\n#EXT-X-PLAYLIST-TYPE:VOD\n' % SECONDS
    for i, name in enumerate(names):
        if i:
            body += '#EXT-X-DISCONTINUITY\n'
        body += '#EXT-X-PROGRAM-DATE-TIME:2026-01-01T00:00:%02d.000Z\n#EXTINF:%d.000,\n%s\n' % (i * SECONDS, SECONDS, name)
    return body + '#EXT-X-ENDLIST\n'


def held():
    fixture = Fixture(build / 'MistController', ffmpeg)
    success, servers = False, []
    try:
        media = fixture.root / 'hls'
        media.mkdir()
        make_segments(media, fixture.tool_env)
        held_requests = []

        class Source(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, *_):
                pass

            def reply(self, send):
                name = self.path.split('?')[0].lstrip('/')
                if name == 'vod.m3u8':
                    body = playlist(['s%d.ts' % i for i in range(SEGMENTS)]).encode()
                elif (media / name).is_file():
                    body = (media / name).read_bytes()
                else:
                    self.send_response(404)
                    self.send_header('Content-Length', '0')
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                if not send:
                    return
                if name == 's%d.ts' % FAILED and not held_requests:
                    held_requests.append(time.monotonic())
                    # Longer than the downloader's 5 s data timeout, and no body at all.
                    time.sleep(7)
                    return
                self.wfile.write(body)

            def do_GET(self):
                self.reply(True)

            def do_HEAD(self):
                self.reply(False)

        server = ThreadingHTTPServer(('127.0.0.1', 0), Source)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        servers.append(server)
        stream = 'hlsheld' + str(os.getpid())
        streams = {stream: {'source': 'http://127.0.0.1:%d/vod.m3u8' % server.server_port}}
        fixture.start(streams_override=streams, extra_protocols=[{'connector': 'HTTPTS'}])
        fixture.streams.update(streams)

        output = fixture.root / 'played.ts'
        with urllib.request.urlopen('http://127.0.0.1:%d/%s.ts' % (fixture.http, stream), timeout=120) as response:
            output.write_bytes(response.read())
        assert held_requests, 'the source never held the segment, so this does not test a held download'
        rows = json.loads(subprocess.run([probe, '-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts',
                                          '-of', 'json', str(output)], env=fixture.tool_env, capture_output=True,
                                         timeout=30).stdout or b'{}').get('packets', [])
        video = [int(row['pts']) / 90 for row in rows if 'pts' in row]
        assert video, ('playback carried no video', output.stat().st_size)
        shifted = [round(t - video[0]) for t in video]
        # Segment i holds the frames at 2000 i + 100 k ms.
        expected = [i * SECONDS * 1000 + k * 1000 // FPS for i in range(SEGMENTS) for k in range(SECONDS * FPS)]
        assert len(shifted) == len(expected) and all(abs(a - b) <= 2 for a, b in zip(shifted, expected)), (
            'played video frames are not every segment at its playlist position', len(shifted), shifted)
        print('PASS a VOD HLS segment held past the data timeout while indexing played at its position with all others',
              flush=True)
        success = True
    finally:
        fixture.close(failed=not success)
        for s in servers:
            s.shutdown()


def header_vars(path):
    data = path.read_bytes()
    at = data.find(b'inputLocalVars\x02')
    assert at >= 0, 'the header carries no input variables'
    at += len(b'inputLocalVars\x02')
    size = struct.unpack('>I', data[at:at + 4])[0]
    return json.loads(data[at + 4:at + 4 + size])


def skipped():
    fixture = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        media = fixture.root / 'hls'
        media.mkdir()
        make_segments(media, fixture.tool_env)
        names = ['s%d.ts' % i for i in range(SEGMENTS)]
        names[FAILED] = 'missing.ts'
        manifest = media / 'chapter.m3u8'
        manifest.write_text(playlist(names))
        stream = 'hlsskip' + str(os.getpid())
        streams = {stream: {'source': str(manifest)}}
        fixture.start(streams_override=streams)
        fixture.streams.update(streams)
        header = media / 'chapter.m3u8.dtsh'

        def indexed():
            with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, stream), timeout=20) as response:
                json.load(response)
            return header.exists() and header.stat().st_size > 0

        until(indexed, 60, 'the input wrote no header')
        entries = header_vars(header)['playlistEntries']['1']
        offsets = {entry[0]: entry[5] for entry in entries}
        assert list(offsets) == names, ('the header lost playlist entries', list(offsets))
        assert offsets['missing.ts'] == 0, ('the unreadable segment took another segment\'s offset', offsets)
        # Segment i starts at 2000 i ms; its media starts at BASE[i] s plus the same encoder delay.
        delays = {name: offsets[name] - (i * SECONDS * 1000 - BASE[i] * 1000) for i, name in enumerate(names)
                  if i != FAILED}
        assert len(set(delays.values())) == 1, ('segments after the unreadable one took other segments\' offsets',
                                                offsets, delays)
        print('PASS an unreadable VOD HLS segment left a gap at its position and the others kept their offsets',
              flush=True)
        success = True
    finally:
        fixture.close(failed=not success)


{'held': held, 'skipped': skipped}[mode]()
