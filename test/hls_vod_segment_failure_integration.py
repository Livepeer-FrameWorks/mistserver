#!/usr/bin/env python3
"""A VOD HLS segment that fails to download never moves the other segments, and never ends playback.

DVR chapter manifests restart the media timestamps at every EXT-X-DISCONTINUITY and place each
segment by its EXT-X-PROGRAM-DATE-TIME. Every mode plays the stream back and checks that each
played segment holds all its video frames at its own playlist position, and all its audio frames.
Each segment is encoded on its own, so its AAC audio, with its encoder delay, lasts a few
milliseconds longer than the segment: the next segment starts before the audio of the previous one
ends.

held       The first download of a middle segment gets headers but no body past the downloader's
           data timeout. The download is retried, so the segment plays.
chunked    The first download of a middle segment, sent chunked without a length, stops halfway past
           the data timeout. The download is retried without repeating the half already received.
retried    A middle segment cannot be downloaded while the input indexes the playlist, and is served
           again for playback. Its index gap stays a gap in playback; the page loads do not abort.
realtime   Every download of a middle segment breaks off halfway while a simulated-live input plays
           it, as the processing of a DVR chapter does. It becomes a gap and the segments after it
           still play.
encrypted  Every segment is AES-128 encrypted and served without range requests.
stopped    A simulated-live stream read with a duration ends after that duration.
recorded   A simulated-live stream recorded from its start to its end keeps every frame up to the
           last one.
processed  The same for a processing stream, which the processing of a DVR chapter records.
gapped     The same for a chapter whose recording has a gap longer than twice the buffer's inactivity
           timeout after a middle segment, processed at twice the real-time speed as a DVR chapter
           is: the input waits out the gap, and the recording finishes with every frame in place.
skipped    A middle segment of a local manifest is missing. The header records its gap and stores no
           per-segment offset that playback would not use."""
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
from test_ports import free_port

build, ffmpeg, probe, mode = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4]
SEGMENTS, FAILED, SECONDS, FPS = 6, 2, 2, 10
LIVE = mode in ('realtime', 'stopped', 'recorded', 'processed', 'gapped')
# Seconds of wall clock time the playlist leaves out after segment FAILED in the gapped mode.
GAP = 80 if mode == 'gapped' else 0
# The simulated-live modes read the middle segment again during playback once the input's 16 MiB
# segment cache no longer holds it: their segments are large, and there is one more of them.
SOURCE = SEGMENTS + 1 if LIVE else SEGMENTS
# Ascending media timestamp bases: an offset taken from another segment moves a segment by whole
# minutes, below zero for a segment that takes the offset of one after it.
BASE = [(i + 1) * 100 for i in range(SOURCE)]
KEY, IV = bytes(range(16)), bytes(range(16, 32))


def make_segments(media, env, large=False):
    """Writes the segments and returns, per segment, the number of audio frames in it and the number
    of those up to its first video frame."""
    # Large segments (about 6 MB) do not all fit in the input's 16 MiB segment cache, so playback
    # downloads the middle one again instead of reading the copy its index kept.
    video = 'testsrc2=size=%s:rate=%d:duration=%d' % ('640x360' if large else '160x90', FPS, SECONDS)
    quality = ['-qp', '14'] if large else []
    for i in range(SOURCE):
        subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i',
                        video + (',noise=alls=60:allf=t' if large else ''), '-f', 'lavfi', '-i',
                        'sine=frequency=440:sample_rate=48000:duration=%d' % SECONDS, '-c:v', 'libx264', '-preset',
                        'ultrafast', *quality, '-g', str(FPS * SECONDS), '-bf', '0', '-pix_fmt', 'yuv420p', '-c:a', 'aac',
                        '-output_ts_offset', str(BASE[i]), '-f', 'mpegts', str(media / ('s%d.ts' % i))],
                       env=env, check=True, timeout=60)
    counts = []
    for i in range(SOURCE):
        first = media_times(env, media / ('s%d.ts' % i), 'v')[0]
        sound = media_times(env, media / ('s%d.ts' % i), 'a')
        counts.append((len(sound), len([t for t in sound if t <= first + 2])))
    return counts


def segment_start(i):
    """Seconds from the start of the playlist to segment i."""
    return i * SECONDS + (GAP if i > FAILED else 0)


def playlist(names, encrypted=False):
    body = '#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%d\n#EXT-X-PLAYLIST-TYPE:VOD\n' % SECONDS
    if encrypted:
        body += '#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x%s\n' % IV.hex()
    for i, name in enumerate(names):
        if i:
            body += '#EXT-X-DISCONTINUITY\n'
        start = segment_start(i)
        body += '#EXT-X-PROGRAM-DATE-TIME:2026-01-01T00:%02d:%02d.000Z\n#EXTINF:%d.000,\n%s\n' % (
            start // 60, start % 60, SECONDS, name)
    return body + '#EXT-X-ENDLIST\n'


def media_times(env, path, kind):
    """Presentation times in milliseconds of the video ('v') or audio ('a') frames in a file."""
    rows = json.loads(subprocess.run([probe, '-v', 'error', '-select_streams', kind + ':0', '-show_entries',
                                      'packet=pts_time', '-of', 'json', str(path)], env=env, capture_output=True,
                                     timeout=30).stdout or b'{}').get('packets', [])
    return [float(row['pts_time']) * 1000 for row in rows if 'pts_time' in row]


def check_positions(fixture, path, played, audio=None):
    """Every video frame of the played segments, and nothing else, at its own playlist position.
    With the audio frame counts of each segment, every audio frame of the played segments as well,
    in order. Playback starts at the first video frame: the audio frames up to it in the first played
    segment are left out, since whether one at the time of that frame is played depends on rounding."""
    video = media_times(fixture.tool_env, path, 'v')
    assert video, ('playback carried no video', path.stat().st_size)
    # Segment i holds the frames at its playlist start + 100 k ms; the first played segment sets the origin.
    origin = video[0] - segment_start(played[0]) * 1000
    shifted = [round(t - origin) for t in video]
    expected = [segment_start(i) * 1000 + k * 1000 // FPS for i in played for k in range(SECONDS * FPS)]
    problems = []
    if len(shifted) != len(expected) or any(abs(a - b) > 2 for a, b in zip(shifted, expected)):
        problems.append(('played video frames are not segments %s at their playlist positions' % played,
                         len(shifted), len(expected), shifted))
    if audio is not None:
        sound = [t for t in media_times(fixture.tool_env, path, 'a') if t > video[0] + 2]
        count = sum(audio[i][0] for i in played) - audio[played[0]][1]
        if len(sound) != count:
            problems.append(('played audio frames are not all audio frames of segments %s' % played, len(sound),
                             count, [round(t - origin) for t in sound]))
        if any(b < a for a, b in zip(sound, sound[1:])):
            problems.append(('played audio frames go back in time', [round(t - origin) for t in sound]))
    assert not problems, problems


def served():
    """Plays the stream from an HTTP source whose middle segment misbehaves as the mode asks."""
    fixture = Fixture(build / 'MistController', ffmpeg)
    success, servers = False, []
    try:
        media = fixture.root / 'hls'
        media.mkdir()
        audio = make_segments(media, fixture.tool_env, large=LIVE and mode != 'gapped')
        if mode == 'encrypted':
            for i in range(SEGMENTS):
                segment = media / ('s%d.ts' % i)
                subprocess.run(['openssl', 'enc', '-aes-128-cbc', '-K', KEY.hex(), '-iv', IV.hex(), '-in', str(segment),
                                '-out', str(segment) + '.enc'], check=True, timeout=30)
                os.replace(str(segment) + '.enc', segment)
        other_port = free_port()
        state = {'indexing': True, 'misbehaved': 0}
        failed = 's%d.ts' % FAILED

        class Source(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, *_):
                pass

            def reply(self, send):
                name = self.path.split('?')[0].lstrip('/')
                if name == 'vod.m3u8':
                    body = playlist(['s%d.ts' % i for i in range(SOURCE)], mode == 'encrypted').encode()
                elif name == 'key.bin':
                    body = KEY
                elif (media / name).is_file():
                    body = (media / name).read_bytes()
                else:
                    self.send_response(404)
                    self.send_header('Content-Length', '0')
                    self.end_headers()
                    return
                if name == failed and mode == 'realtime' and not state['indexing'] and send:
                    # Every download during playback ends halfway through the declared length.
                    state['misbehaved'] += 1
                    self.send_response(200)
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body[:len(body) // 2])
                    self.wfile.flush()
                    self.close_connection = True
                    return
                if name == failed and mode == 'retried' and state['indexing']:
                    # Redirected to another port of this host, which an input's source may not lead to.
                    state['misbehaved'] += 1
                    self.send_response(302)
                    self.send_header('Location', 'http://127.0.0.1:%d/%s' % (other_port, name))
                    self.send_header('Content-Length', '0')
                    self.end_headers()
                    return
                if name == failed and mode == 'chunked':
                    if not send:
                        # No HEAD either: the reader learns no length before the body.
                        self.send_response(405)
                        self.send_header('Content-Length', '0')
                        self.end_headers()
                        return
                    self.send_response(200)
                    self.send_header('Transfer-Encoding', 'chunked')
                    self.end_headers()
                    half = len(body) // 2
                    parts = [body[:half], body[half:]]
                    if not state['misbehaved']:
                        state['misbehaved'] += 1
                        self.wfile.write(b'%x\r\n%s\r\n' % (half, parts[0]))
                        self.wfile.flush()
                        # Longer than the downloader's 5 s data timeout.
                        time.sleep(7)
                        self.close_connection = True
                        return
                    for part in parts:
                        self.wfile.write(b'%x\r\n%s\r\n' % (len(part), part))
                    self.wfile.write(b'0\r\n\r\n')
                    return
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                if not send:
                    return
                if name == failed and mode == 'held' and not state['misbehaved']:
                    state['misbehaved'] += 1
                    # Longer than the downloader's 5 s data timeout, and no body at all.
                    time.sleep(7)
                    return
                if name == 's%d.ts' % (SOURCE - 1) and state['indexing']:
                    # The header reads the segments in order: it is done with the last one.
                    state['indexing'] = False
                self.wfile.write(body)

            def do_GET(self):
                self.reply(True)

            def do_HEAD(self):
                self.reply(False)

        server = ThreadingHTTPServer(('127.0.0.1', 0), Source)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        servers.append(server)
        stream = 'hls%s%d' % (mode, os.getpid())
        config = {'source': 'http://127.0.0.1:%d/vod.m3u8' % server.server_port}
        if LIVE:
            config['realtime'] = True
        if mode in ('processed', 'gapped'):
            # A processing stream, as the one a DVR chapter is finalized through.
            config.update({'process_controlled_realtime': True, 'realtime_speed': 2 if mode == 'gapped' else 1,
                           'processes': []})
        streams = {stream: config}
        fixture.start(streams_override=streams, extra_protocols=[{'connector': 'HTTPTS'}])
        fixture.streams.update(streams)
        output = fixture.root / 'played.ts'
        url = 'http://127.0.0.1:%d/%s.ts' % (fixture.http, stream)
        if LIVE:
            # Boots the simulated-live input, which feeds the stream at its own pace.
            with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, stream), timeout=30) as response:
                response.read()
        if mode in ('recorded', 'processed', 'gapped'):
            # The push a chapter's processing starts: the output process records the stream to a file.
            output = fixture.root / 'recorded.mkv'
            recorder = subprocess.Popen([str(build / 'MistOutEBML'), '-s', stream, str(output)], env=fixture.env,
                                        stdout=fixture.log, stderr=subprocess.STDOUT)
            fixture.children.append(recorder)
            assert recorder.wait(timeout=180) == 0, 'the recording exited with an error'
        else:
            # Read from the start, unpaced so the reader keeps up with the feed, until the duration
            # in seconds or the end of the stream.
            if mode == 'stopped':
                url += '?start=0&rate=0&duration=%d' % ((FAILED + 1) * SECONDS)
            elif LIVE:
                url += '?start=0&rate=0'
            with urllib.request.urlopen(url, timeout=120) as response:
                output.write_bytes(response.read())
        if mode not in ('encrypted', 'stopped', 'recorded', 'processed', 'gapped'):
            assert state['misbehaved'], 'the source never misbehaved, so this does not test a failing download'
        played = [i for i in range(SOURCE) if not (mode in ('retried', 'realtime') and i == FAILED)]
        if mode == 'stopped':
            played = list(range(FAILED + 1))
        check_positions(fixture, output, played, None if mode == 'stopped' else audio)
        print('PASS %s: the played segments %s sit at their playlist positions' % (mode, played), flush=True)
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
        audio = make_segments(media, fixture.tool_env)
        names = ['s%d.ts' % i for i in range(SEGMENTS)]
        names[FAILED] = 'missing.ts'
        manifest = media / 'chapter.m3u8'
        manifest.write_text(playlist(names))
        stream = 'hlsskip' + str(os.getpid())
        streams = {stream: {'source': str(manifest)}}
        fixture.start(streams_override=streams, extra_protocols=[{'connector': 'HTTPTS'}])
        fixture.streams.update(streams)
        header = media / 'chapter.m3u8.dtsh'

        def indexed():
            with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (fixture.http, stream), timeout=20) as response:
                json.load(response)
            return header.exists() and header.stat().st_size > 0

        until(indexed, 60, 'the input wrote no header')
        variables = header_vars(header)
        entries = variables['playlistEntries']['1']
        assert [entry[0] for entry in entries] == names, ('the header lost playlist entries', entries)
        # Entry fields: name, index, UTC, duration, timestamp, wait, IV, key. Playback derives a
        # segment's time offset from the segment itself, so the header stores none.
        assert all(len(entry) == 8 for entry in entries), ('the header stores fields playback does not use', entries)
        assert variables.get('skippedSegments', {}).get('1') == [FAILED + 1], (
            'the header does not record the missing segment as a gap', variables.get('skippedSegments'))
        output = fixture.root / 'played.ts'
        with urllib.request.urlopen('http://127.0.0.1:%d/%s.ts' % (fixture.http, stream), timeout=120) as response:
            output.write_bytes(response.read())
        check_positions(fixture, output, [i for i in range(SEGMENTS) if i != FAILED], audio)
        print('PASS skipped: the missing segment is a gap in the header and in playback', flush=True)
        success = True
    finally:
        fixture.close(failed=not success)


skipped() if mode == 'skipped' else served()
