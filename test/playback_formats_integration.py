#!/usr/bin/env python3
"""Request playback formats from a running controller and check what each one answers.

Usage: playback_formats_integration.py <build dir> <ffmpeg> <ffprobe> <case>
"""
from pathlib import Path
import http.client
import json
import os
import re
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from controller_capacity_lifecycle_integration import Fixture
from test_ports import free_port

build, ffmpeg, ffprobe, case = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4]


def fetch(fixture, path, timeout=15, limit=None):
    """Return (status, headers, body) for a GET, or (None, None, None) when nothing arrives in time."""
    url = 'http://127.0.0.1:%d%s' % (fixture.http, path)
    try:
        with urllib.request.urlopen(url, timeout=timeout) as response:
            return response.status, response.headers, response.read(limit) if limit else response.read()
    except urllib.error.HTTPError as error:
        return error.code, error.headers, error.read()
    except (OSError, http.client.HTTPException):
        return None, None, None


def make_media(fixture, name, args, encoder=ffmpeg):
    path = fixture.root / name
    subprocess.run([encoder, '-hide_banner', '-loglevel', 'error', '-y', *args, str(path)],
                   env=fixture.tool_env, check=True, timeout=60)
    return path


def tracks(fixture):
    return tracks_of(fixture, fixture.stream)


def tracks_of(fixture, stream):
    deadline = time.monotonic() + 30
    while True:
        status, _, body = fetch(fixture, '/json_%s.js' % stream, timeout=max(1, deadline - time.monotonic()))
        assert status == 200, ('stream info unavailable', status)
        info = json.loads(body)
        if info.get('meta', {}).get('tracks'):
            return info['meta']['tracks'].values()
        assert info.get('error') in ('Stream is booting', 'Stream is initializing', 'Stream is waiting for data') and time.monotonic() < deadline, (
            'stream metadata unavailable', info.get('error'))
        time.sleep(0.1)


def case_mss_live(fixture):
    port = free_port()
    fixture.start(streams_override={fixture.stream: {'source': 'push://'}},
                  extra_protocols=[{'connector': 'CMAF'}, {'connector': 'SDP'}, {'connector': 'RTMP', 'interface': '127.0.0.1', 'port': port}])
    publisher = subprocess.Popen([ffmpeg, '-hide_banner', '-loglevel', 'error', '-re',
                                  '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10',
                                  '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                                  '-t', '60', '-c:v', 'libx264', '-preset', 'veryfast', '-bf', '0', '-g', '20',
                                  '-c:a', 'aac', '-flvflags', 'no_metadata', '-f', 'flv',
                                  'rtmp://127.0.0.1:%d/live/%s' % (port, fixture.stream)],
                                 env=fixture.tool_env, stdout=fixture.log, stderr=subprocess.STDOUT)
    fixture.children.append(publisher)
    time.sleep(8)
    base = '/cmaf/%s/' % fixture.stream
    # A proxy can pool the HTTP connection between unrelated viewer requests.
    conn = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=6)
    try:
        conn.request('GET', '/%s.sdp?tkn=smooth-test' % fixture.stream)
        description = conn.getresponse()
        assert description.status == 200 and b'm=video' in description.read(), 'SDP unavailable'
        conn.request('GET', base + 'Manifest?tkn=smooth-test')
        manifest = conn.getresponse()
        status, body = manifest.status, manifest.read()
    finally:
        conn.close()
    assert status == 200 and body, ('live Smooth manifest unavailable', status, publisher.poll())
    root = ET.fromstring(body)
    video = root.find('StreamIndex[@Type="video"]')
    assert root.get('IsLive') == 'TRUE' and video is not None, body[:100]
    chunk = video.get('Url').replace('{bitrate}', video.find('QualityLevel').get('Bitrate'))
    chunk = chunk.replace('{start_time}', video.find('c').get('t'))
    status, _, data = fetch(fixture, base + chunk + '?tkn=smooth-test')
    assert status == 200 and b'moof' in data[:64] and b'mdat' in data, (chunk, status, (data or b'')[:64])


def case_rolling_hls_tracks(fixture):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    import threading

    inventories = []

    class Inventory(BaseHTTPRequestHandler):
        def do_POST(self):
            stream, tracks = self.rfile.read(int(self.headers['Content-Length'])).decode().splitlines()[:2]
            if stream == fixture.stream:
                inventories.append({t['codec'] for t in json.loads(tracks).values()})
            self.send_response(200)
            self.send_header('Content-Length', '2')
            self.end_headers()
            self.wfile.write(b'OK')

    playlist = make_media(fixture, 'rolling.m3u8', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-f', 'lavfi', '-i', 'sine=sample_rate=48000',
        '-t', '18', '-c:v', 'libx264', '-bf', '0', '-g', '20', '-c:a', 'aac', '-hls_time', '2',
        '-hls_playlist_type', 'event', '-hls_flags', 'omit_endlist', '-f', 'hls'])
    with ThreadingHTTPServer(('127.0.0.1', 0), Inventory) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            fixture.streams.add(fixture.stream)
            fixture.start(streams_override={fixture.stream: {'source': str(playlist)}},
                          triggers_override={'LIVE_TRACK_LIST': [{'handler': 'http://127.0.0.1:%d/' % server.server_port,
                                                                  'sync': False}]})
            expected = {t['codec'] for t in tracks(fixture)}
            assert expected == {'H264', 'AAC'}, expected
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline and expected not in inventories:
                time.sleep(0.1)
            assert expected in inventories, ('missing rolling HLS track inventory', expected, inventories)
        finally:
            server.shutdown()


def case_aac_rolling_range(fixture):
    playlist = make_media(fixture, 'dvr.m3u8', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-f', 'lavfi', '-i', 'sine=sample_rate=48000',
        '-t', '48', '-c:v', 'libx264', '-bf', '0', '-g', '20', '-c:a', 'aac', '-hls_time', '24',
        '-hls_playlist_type', 'event', '-hls_flags', 'omit_endlist+program_date_time', '-f', 'hls'])
    fixture.streams.add(fixture.stream)
    fixture.start(streams_override={fixture.stream: {'source': str(playlist)}}, extra_protocols=[{'connector': 'AAC'}])
    deadline = time.monotonic() + 30
    while True:
        audio = next((t for t in tracks(fixture) if t['codec'] == 'AAC'), None)
        if audio and audio['lastms'] - audio['firstms'] >= 47900:
            break
        assert time.monotonic() < deadline, 'DVR audio never became available'
        time.sleep(0.1)
    # The range extends a second beyond the newest published segment. The
    # available three seconds must play even when the next segment is late.
    start = audio['lastms'] - 3000
    status, _, body = fetch(fixture, '/%s.aac?start=%d&duration=4&dl=1' % (fixture.stream, start))
    assert status == 200 and body, ('empty AAC range at the DVR tail', status, len(body or b''))
    frames = probe_body(fixture, body, 'tail.aac')
    assert 135 <= frames.get('aac', 0) <= 145, ('expected three seconds of AAC at 48 kHz', frames)


def case_srt_rolling_dvr(fixture):
    # Between DVR segment publications the last packet can remain unchanged
    # for tens of seconds. A new viewer must decode from the available segment.
    port = free_port()
    playlist = make_media(fixture, 'dvr.m3u8', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-f', 'lavfi', '-i', 'sine=sample_rate=48000',
        '-t', '24', '-c:v', 'libx264', '-bf', '0', '-g', '20', '-c:a', 'aac', '-hls_time', '24',
        '-hls_playlist_type', 'event', '-hls_flags', 'omit_endlist', '-f', 'hls'])
    fixture.streams.add(fixture.stream)
    fixture.start(streams_override={fixture.stream: {'source': str(playlist)}},
                  extra_protocols=[{'connector': 'TSSRT', 'interface': '127.0.0.1', 'port': port}])
    deadline = time.monotonic() + 30
    while not any(t['codec'] == 'H264' and t['lastms'] >= 23900 for t in tracks(fixture)):
        assert time.monotonic() < deadline, 'DVR segment never became available'
        time.sleep(0.1)
    url = 'srt://127.0.0.1:%d/?streamid=%s' % (port, fixture.stream)
    viewer = subprocess.run([ffmpeg, '-v', 'error', '-analyzeduration', '500000', '-i', url, '-map', '0:v:0',
                             '-frames:v', '1', '-f', 'framemd5', '-'], env=fixture.tool_env,
                            capture_output=True, text=True, timeout=15)
    assert viewer.returncode == 0 and any(line.startswith('0,') for line in viewer.stdout.splitlines()), (
        'SRT did not deliver a decodable DVR frame', viewer.stderr[-500:])


def case_hds_rewrite(fixture):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    import threading

    class Rewrite(BaseHTTPRequestHandler):
        def do_POST(self):
            self.rfile.read(int(self.headers['Content-Length']))
            self.send_response(200)
            self.send_header('Content-Length', str(len(fixture.stream)))
            self.end_headers()
            self.wfile.write(fixture.stream.encode())

    with ThreadingHTTPServer(('127.0.0.1', 0), Rewrite) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            fixture.start(media='mp4', extra_protocols=[{'connector': 'HDS'}],
                          triggers_override={'PLAY_REWRITE': [{'handler': 'http://127.0.0.1:%d/' % server.server_port,
                                                               'sync': True, 'default': ''}]})
            base = '/dynamic/x/'
            status, _, manifest = fetch(fixture, base + 'manifest.f4m')
            assert status == 200 and manifest, ('HDS manifest unavailable', status)
            links = ET.fromstring(manifest).findall('{*}bootstrapInfo')
            assert links, 'no HDS bootstraps'
            for link in links:
                status, _, data = fetch(fixture, base + link.get('url'))
                assert status == 200 and data and data[4:8] == b'abst', ('rewritten HDS bootstrap', link.get('url'), status)
                assert int.from_bytes(data[:4], 'big') == len(data), 'truncated bootstrap'
            for name in ('bogus.abst', '999999.abst'):
                status, _, _ = fetch(fixture, base + name)
                assert status == 404, ('invalid HDS bootstrap', name, status)
        finally:
            server.shutdown()


def case_srt_viewer_session(fixture):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    import threading
    import urllib.parse

    requests = []

    class Rewrite(BaseHTTPRequestHandler):
        def do_POST(self):
            requests.append(self.rfile.read(int(self.headers['Content-Length'])).decode().split('\n'))
            body = fixture.stream.encode()
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    port = free_port()
    session = '01952eb6-87a5-79b3-81d0-bfe8256a5084'
    with ThreadingHTTPServer(('127.0.0.1', 0), Rewrite) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            fixture.start(media='mp4', extra_protocols=[{'connector': 'TSSRT', 'interface': '127.0.0.1', 'port': port}],
                          triggers_override={'PLAY_REWRITE': [{'handler': 'http://127.0.0.1:%d/' % server.server_port,
                                                               'sync': True, 'default': ''}]})
            streamid = fixture.stream + '?tkn=' + session
            url = 'srt://127.0.0.1:%d?' % port + urllib.parse.urlencode({'streamid': streamid})
            # FFmpeg versions differ on whether they percent-decode the URL's
            # streamid before passing it to libsrt. Exercise both wire forms.
            endpoint = 'srt://127.0.0.1:%d' % port
            for args in ([url], ['-srt_streamid', urllib.parse.quote(streamid, safe=''), endpoint],
                         ['-srt_streamid', streamid, endpoint]):
                requests.clear()
                probe = subprocess.run([ffprobe, '-v', 'error', '-show_entries', 'stream=codec_type', '-of', 'json', *args],
                                       env=fixture.tool_env, capture_output=True, text=True, timeout=40)
                assert requests, ('no SRT PLAY_REWRITE', probe.stderr[-300:])
                stream, _, connector, request_url, _, _, token = requests[-1][:7]
                assert stream == fixture.stream and connector == 'TSSRT' and token == session, requests
                assert urllib.parse.parse_qs(urllib.parse.urlsplit(request_url).query)['tkn'] == [session], requests
                assert probe.returncode == 0 and 'video' in probe.stdout, probe.stderr[-500:]
        finally:
            server.shutdown()


def case_wav_track_selection(fixture):
    tone = ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=2']
    sources = {codec: make_media(fixture, codec + '.mkv', [*tone, '-c:a', codec]) for codec in ('aac', 'pcm_s16le')}
    streams = {fixture.stream + key: {'source': str(path)} for key, path in sources.items()}
    fixture.streams.update(streams)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'WAV'}])
    status, _, body = fetch(fixture, '/%saac.wav' % fixture.stream, timeout=30)
    assert status == 404, ('WAV must refuse a stream without compatible audio before sending headers', status, (body or b'')[:24])
    status, _, body = fetch(fixture, '/%spcm_s16le.wav' % fixture.stream, timeout=30)
    assert status == 200 and body.startswith(b'RIFF') and body[8:12] == b'WAVE' and len(body) > 1024, (
        'compatible WAV stream missing', status, (body or b'')[:24])


def case_dash_vod_late_audio(fixture):
    # Audio that starts after the video's first keyframe.
    source = make_media(fixture, 'late-audio.mkv', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=8',
        '-itsoffset', '0.1', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=8',
        '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-bf', '0', '-c:a', 'aac'])
    fixture.start(streams_override={fixture.stream: {'source': str(source)}}, extra_protocols=[{'connector': 'CMAF'}])
    first = {track['type']: track['firstms'] for track in tracks(fixture)}
    assert first['audio'] > first['video'], ('fixture audio does not start after video', first)
    status, _, body = fetch(fixture, '/cmaf/%s/index.mpd' % fixture.stream, timeout=30)
    assert status == 200, ('DASH manifest unavailable', status, body)
    ns = {'d': 'urn:mpeg:dash:schema:mpd:2011'}
    mpd = ET.fromstring(body)
    duration_ms = max(track['lastms'] for track in tracks(fixture))
    checked = set()
    for adaptation in mpd.iter('{%s}AdaptationSet' % ns['d']):
        template = adaptation.find('d:SegmentTemplate', ns)
        times = [int(s.get('t')) for s in template.iter('{%s}S' % ns['d']) if s.get('t') is not None]
        assert times, ('AdaptationSet without a timeline start', ET.tostring(adaptation))
        start = times[0]
        assert start <= duration_ms, ('DASH segment start lies outside the presentation', adaptation.get('mimeType'), start)
        for representation in adaptation.iter('{%s}Representation' % ns['d']):
            media = template.get('media').replace('$RepresentationID$', representation.get('id')).replace('$Time$', str(start))
            status, _, segment = fetch(fixture, '/cmaf/%s/%s' % (fixture.stream, media), timeout=30)
            assert status == 200 and segment, ('first DASH segment unavailable', adaptation.get('mimeType'), media, status, segment[:200] if segment else segment)
            checked.add(adaptation.get('mimeType'))
    assert checked == {'video/mp4', 'audio/mp4'}, ('DASH manifest lacks an audio or video set', checked)
    probe = subprocess.run([ffprobe, '-v', 'error', '-show_entries', 'stream=codec_type', '-of', 'json',
                            'http://127.0.0.1:%d/cmaf/%s/index.mpd' % (fixture.http, fixture.stream)],
                           env=fixture.tool_env, capture_output=True, text=True, timeout=60)
    kinds = sorted(stream['codec_type'] for stream in json.loads(probe.stdout or '{}').get('streams', []))
    assert probe.returncode == 0 and kinds == ['audio', 'video'], ('ffprobe cannot read the DASH VoD', probe.returncode, kinds, probe.stderr[-2000:])
    print('PASS DASH VoD with late audio starts every set inside the presentation', flush=True)


def probe_body(fixture, body, name):
    path = fixture.root / name
    path.write_bytes(body)
    probe = subprocess.run([ffprobe, '-v', 'error', '-count_frames', '-show_entries', 'stream=codec_name,nb_read_frames',
                            '-of', 'json', str(path)], env=fixture.tool_env, capture_output=True, text=True, timeout=60)
    assert probe.returncode == 0, (name, 'ffprobe failed', probe.stderr[-2000:])
    return {stream['codec_name']: int(stream.get('nb_read_frames') or 0) for stream in json.loads(probe.stdout)['streams']}


def case_ogg_vod(fixture):
    sources = {
        'theora': make_media(fixture, 'theora.mkv', [
            '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=4',
            '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
            '-c:v', 'libtheora', '-g', '25', '-c:a', 'libvorbis']),
        'opus': make_media(fixture, 'opus.webm', [
            '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=4',
            '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
            '-c:v', 'libvpx', '-deadline', 'realtime', '-cpu-used', '8', '-c:a', 'libopus']),
    }
    expected = {'theora': {'theora', 'vorbis'}, 'opus': {'opus'}}
    streams = {fixture.stream + name: {'source': str(path)} for name, path in sources.items()}
    fixture.streams.update(streams)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'OGG'}])
    for name in sources:
        status, headers, body = fetch(fixture, '/%s%s.ogg' % (fixture.stream, name), timeout=20)
        assert status == 200, (name, 'OGG VoD sent no response', status)
        assert headers.get('Content-Type') == 'video/ogg', (name, headers.get('Content-Type'))
        assert body[:4] == b'OggS', (name, 'OGG body does not start with a page', body[:64])
        frames = probe_body(fixture, body, name + '.ogg')
        assert set(frames) == expected[name] and all(frames.values()), (name, 'OGG lacks decodable streams', frames)
        print('PASS OGG VoD', name, frames, flush=True)


def case_content_types(fixture):
    common = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=6',
              '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=6', '-c:a', 'aac']
    sources = {
        'avc': make_media(fixture, 'avc.mp4', [*common, '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-bf', '0']),
        'hevc': make_media(fixture, 'hevc.mp4', [*common, '-c:v', 'libx265', '-preset', 'ultrafast', '-g', '25', '-bf', '0',
                                                 '-x265-params', 'log-level=error', '-tag:v', 'hvc1']),
    }
    streams = {fixture.stream + name: {'source': str(path)} for name, path in sources.items()}
    fixture.streams.update(streams)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'CMAF'}, {'connector': 'SDP'}, {'connector': 'H264'}])
    avc, hevc = fixture.stream + 'avc', fixture.stream + 'hevc'
    expected = {
        '/%s.mkv' % avc: 'video/x-matroska',
        '/%s.webm' % avc: 'video/webm',
        '/cmaf/%s/Manifest' % avc: 'application/vnd.ms-sstr+xml',
        '/%s.sdp' % avc: 'application/sdp',
        '/%s.h264' % avc: 'video/h264',
        '/%s.h264' % hevc: 'video/h265',
    }
    wrong = {}
    for path, content_type in expected.items():
        status, headers, body = fetch(fixture, path, timeout=20, limit=4096)
        assert status == 200 and body, (path, 'no media response', status)
        if headers.get('Content-Type') != content_type:
            wrong[path] = (headers.get('Content-Type'), content_type)
    assert not wrong, ('wrong Content-Type (sent, expected)', wrong)
    print('PASS every format names its own media type', flush=True)


def case_well_known(fixture):
    fixture.start(streams_override={})
    for path in ('/.well-known/security.txt', '/.well-known/apple-app-site-association', '/.well-known/acme-challenge/none'):
        status, _, _ = fetch(fixture, path, timeout=10)
        assert status == 404, (path, 'expected 404', status)
    print('PASS every unserved /.well-known/ path answers 404', flush=True)


def case_no_flash_player(fixture):
    source = make_media(fixture, 'flash.mp4', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=4',
        '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
        '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-bf', '0', '-c:a', 'aac'])
    fixture.start(streams_override={fixture.stream: {'source': str(source)}},
                  extra_protocols=[{'connector': 'FLV'}, {'connector': 'HDS'}, {'connector': 'RTMP', 'port': free_port()}])
    status, _, body = fetch(fixture, '/json_%s.js' % fixture.stream, timeout=30)
    assert status == 200, ('stream info unavailable', status)
    sources = json.loads(body)['source']
    assert {'flash/7', 'flash/11'} <= {entry['type'] for entry in sources}, ('FLV or HDS not listed', sources)
    listed = {entry['type']: entry['player_url'] for entry in sources if 'player_url' in entry}
    capabilities = fixture.request({'capabilities': True})['capabilities']['connectors']
    declared = {name: method['player_url'] for name, connector in capabilities.items()
                for method in connector.get('methods', []) if 'player_url' in method}
    assert not listed and not declared, ('player_url names a file nothing serves', listed, declared)
    for path in ('/flashplayer.swf', '/oldflashplayer.swf'):
        status, _, _ = fetch(fixture, path, timeout=10)
        assert status != 200, (path, 'served')
    print('PASS no source points players at a Flash player', flush=True)


def case_outputs_map(fixture):
    rtmp = free_port()
    fixture.start(streams_override={}, extra_protocols=[{'connector': 'JPG'}, {'connector': 'WSRaw'}, {'connector': 'HTTPTS'},
                                                        {'connector': 'RTMP', 'port': rtmp}])
    expected = {
        'HTTP': 'http://HOST:%d/$.html' % fixture.http,
        'JPG': 'http://HOST:%d/$.jpg' % fixture.http,
        'WSRaw': 'ws://HOST:%d/$.raw' % fixture.http,
        'WebRTC': 'ws://HOST:%d/webrtc/$' % fixture.http,
        'HTTPTS': 'http://HOST:%d/$.ts' % fixture.http,
        'RTMP': 'rtmp://HOST:%d/play/$' % rtmp,
    }
    outputs = {}
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        outputs = fixture.stats().get('outputs', {})
        if set(expected) <= set(outputs):
            break
        time.sleep(0.5)
    wrong = {name: (outputs.get(name), url) for name, url in expected.items() if outputs.get(name) != url}
    assert not wrong, ('controller outputs map (sent, expected)', wrong)
    print('PASS the controller outputs map names reachable URLs', flush=True)


def case_flac_vod(fixture):
    source = make_media(fixture, 'audio.flac', [
        '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=5', '-c:a', 'flac'])
    fixture.start(streams_override={fixture.stream: {'source': str(source)}}, extra_protocols=[{'connector': 'FLAC'}])
    status, headers, body = fetch(fixture, '/%s.flac' % fixture.stream, timeout=30)
    assert status == 200 and headers.get('Content-Type') == 'audio/flac', (status, headers and headers.get('Content-Type'))
    assert body[:4] == b'fLaC', ('FLAC VoD sent no stream header', len(body or b''), (body or b'')[:16])
    frames = probe_body(fixture, body, 'served.flac')
    expected = probe_body(fixture, source.read_bytes(), 'expected.flac')
    assert frames == expected and frames.get('flac'), ('FLAC VoD lost frames (served, source)', frames, expected)
    print('PASS FLAC VoD serves every frame', frames, flush=True)


def box_payload(data, kind):
    at = data.find(kind)
    assert at >= 4, ('missing box', kind)
    return data[at + 4:]


def media_seconds(init, segment):
    """Return the first decode time of a CMAF segment in seconds, read from its tfdt and its init's mdhd."""
    mdhd = box_payload(init, b'mdhd')
    timescale = struct.unpack_from('>I', mdhd, 20 if mdhd[0] == 1 else 12)[0]
    tfdt = box_payload(segment, b'tfdt')
    decode = struct.unpack_from('>Q' if tfdt[0] == 1 else '>I', tfdt, 4)[0]
    return decode / timescale


def get(fixture, path):
    status, _, body = fetch(fixture, path, timeout=30)
    assert status == 200 and body, (path, status, body[:200] if body else body)
    return body


def dash_starts(fixture, stream):
    """Per media type: (first timeline t in seconds, first segment tfdt in seconds)."""
    ns = {'d': 'urn:mpeg:dash:schema:mpd:2011'}
    base = '/cmaf/%s/' % stream
    starts = {}
    for adaptation in ET.fromstring(get(fixture, base + 'index.mpd')).iter('{%s}AdaptationSet' % ns['d']):
        template = adaptation.find('d:SegmentTemplate', ns)
        scale = int(template.get('timescale', '1'))
        start = int(next(s.get('t') for s in template.iter('{%s}S' % ns['d']) if s.get('t') is not None))
        representation = adaptation.find('d:Representation', ns).get('id')
        init = get(fixture, base + template.get('initialization').replace('$RepresentationID$', representation))
        media = template.get('media').replace('$RepresentationID$', representation).replace('$Time$', str(start))
        starts[adaptation.get('mimeType').split('/')[0]] = (start / scale, media_seconds(init, get(fixture, base + media)))
    return starts


def hls_starts(fixture, stream):
    """Per media type: the first segment's tfdt in seconds."""
    base = '/cmaf/%s/' % stream
    master = get(fixture, base + 'index.m3u8').decode()
    renditions = {'audio': re.search(r'TYPE=AUDIO.*URI="([^"]+)"', master).group(1),
                  'video': next(line for line in master.splitlines() if line and not line.startswith('#'))}
    starts = {}
    for kind, uri in renditions.items():
        folder = base + uri.split('/', 1)[0] + '/'
        playlist = get(fixture, base + uri).decode()
        init = get(fixture, folder + re.search(r'EXT-X-MAP:URI="([^"]+)"', playlist).group(1))
        segment = next(line for line in playlist.splitlines() if line and not line.startswith('#'))
        starts[kind] = media_seconds(init, get(fixture, folder + segment))
    return starts


def case_cmaf_vod_av_offset(fixture):
    common = ['-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-bf', '0', '-c:a', 'aac']
    video = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=8']
    audio = ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=8']
    sources = {
        'lateaudio': make_media(fixture, 'late-audio.mkv', [*video, '-itsoffset', '0.2', *audio, *common]),
        'latevideo': make_media(fixture, 'late-video.mkv', ['-itsoffset', '0.2', *video, *audio, *common]),
    }
    streams = {fixture.stream + name: {'source': str(path)} for name, path in sources.items()}
    fixture.streams.update(streams)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'CMAF'}])
    wrong = {}
    for name in sources:
        stream = fixture.stream + name
        first = {track['type']: track['firstms'] for track in tracks_of(fixture, stream)}
        expected = (first['audio'] - first['video']) / 1000
        assert abs(expected) >= 0.1, (name, 'fixture tracks start together', first)
        dash = dash_starts(fixture, stream)
        for kind, (timeline, decode) in dash.items():
            # The first sample may follow the segment start by less than a frame.
            if not 0 <= decode - timeline < 0.05:
                wrong[(name, 'DASH timeline vs tfdt', kind)] = (timeline, decode)
        hls = hls_starts(fixture, stream)
        for kind, starts in (('DASH', {k: v[1] for k, v in dash.items()}), ('HLS', hls)):
            offset = starts['audio'] - starts['video']
            if abs(offset - expected) > 0.03:
                wrong[(name, kind)] = (round(offset, 3), expected)
    assert not wrong, ('audio start minus video start (served, source)', wrong)
    print('PASS VoD CMAF keeps the source offset between audio and video', flush=True)

def case_ogg_input(fixture):
    common = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=4',
              '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4']
    sources = {
        'theora': make_media(fixture, 'theora.ogg', [*common, '-c:v', 'libtheora', '-g', '25', '-c:a', 'libvorbis']),
        'opus': make_media(fixture, 'opus.ogg', ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
                                                 '-c:a', 'libopus']),
    }
    streams = {fixture.stream + name: {'source': str(path)} for name, path in sources.items()}
    fixture.streams.update(streams)
    fixture.start(streams_override=streams)
    for name, path in sources.items():
        status, _, body = fetch(fixture, '/%s%s.mkv' % (fixture.stream, name), timeout=30)
        assert status == 200 and body, (name, 'Ogg source served nothing', status)
        served = probe_body(fixture, body, name + '.mkv')
        expected = probe_body(fixture, path.read_bytes(), name + '-source.ogg')
        assert served == expected, (name, 'Ogg source frames (served, source)', served, expected)
        lengths = [float(subprocess.check_output([ffprobe, '-v', 'error', '-show_entries', 'format=duration', '-of', 'csv=p=0', str(f)],
                                                 env=fixture.tool_env, text=True)) for f in (fixture.root / (name + '.mkv'), path)]
        assert abs(lengths[0] - lengths[1]) < 0.1, (name, 'Ogg source duration (served, source)', lengths)
        # A later start reads from the page of the key before it.
        status, _, body = fetch(fixture, '/%s%s.mkv?start=2000' % (fixture.stream, name), timeout=30)
        assert status == 200 and body, (name, 'Ogg source served nothing from 2 s', status)
        tail = probe_body(fixture, body, name + '-tail.mkv')
        assert set(tail) == set(expected) and all(0.3 * expected[c] < tail[c] < 0.7 * expected[c] for c in tail), (
            name, 'Ogg source from 2 s (served, whole source)', tail, expected)
        print('PASS Ogg input', name, served, 'from 2 s', tail, flush=True)


def case_flac_init_forms(fixture):
    # Enhanced FLV carries a FLAC track's STREAMINFO without the fLaC file header a .flac file has.
    tone = ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=5', '-c:a', 'flac']
    # The distro tools predate Enhanced FLV. CI builds a pinned FFmpeg and ffprobe together.
    encoder = os.environ.get('MIST_WHIP_FFMPEG', ffmpeg)
    reader = str(Path(encoder).with_name('ffprobe')) if 'MIST_WHIP_FFMPEG' in os.environ else ffprobe
    sources = {'flv': make_media(fixture, 'audio.flv', tone, encoder), 'file': make_media(fixture, 'audio.flac', tone, encoder)}
    streams = {fixture.stream + name: {'source': str(path)} for name, path in sources.items()}
    fixture.streams.update(streams)
    rtmp = free_port()
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'FLAC'}, {'connector': 'RTMP', 'port': rtmp}])
    expected = probe_body(fixture, sources['file'].read_bytes(), 'expected.flac')
    status, headers, body = fetch(fixture, '/%sflv.flac' % fixture.stream, timeout=30)
    assert status == 200 and headers.get('Content-Type') == 'audio/flac', (status, headers and headers.get('Content-Type'))
    assert body[:4] == b'fLaC', ('FLAC from a bare STREAMINFO lacks the file header', (body or b'')[:16])
    frames = probe_body(fixture, body, 'served.flac')
    assert frames == expected and frames.get('flac'), ('FLAC from FLV lost frames (served, source)', frames, expected)
    # Enhanced RTMP sends the bare STREAMINFO, also for a track read from a .flac file.
    probe = subprocess.run([reader, '-v', 'error', '-show_entries', 'stream=codec_name,extradata_size,sample_rate', '-of', 'json',
                            'rtmp://127.0.0.1:%d/play/%sfile' % (rtmp, fixture.stream)],
                           env=fixture.tool_env, capture_output=True, text=True, timeout=60)
    streams = json.loads(probe.stdout or '{}').get('streams', [])
    assert probe.returncode == 0 and streams and streams[0].get('codec_name') == 'flac', ('RTMP FLAC unreadable', probe.stderr[-1000:], streams)
    assert streams[0].get('extradata_size') == 34 and streams[0].get('sample_rate') == '48000', ('RTMP FLAC sequence header', streams)
    print('PASS FLAC init is a file header for .flac and a bare STREAMINFO for RTMP', frames, streams, flush=True)

def ebml_clusters(body):
    """Return (declared end, end of its last whole element) of the Segment and of each of its Clusters."""
    def head(at):
        ident = 1 + next(bit for bit in range(8) if body[at] & (0x80 >> bit))
        size = 1 + next(bit for bit in range(8) if body[at + ident] & (0x80 >> bit))
        value = int.from_bytes(body[at + ident:at + ident + size], 'big') & ((1 << (7 * size)) - 1)
        return int.from_bytes(body[at:at + ident], 'big'), at + ident + size, at + ident + size + value

    at, spans = head(0)[2], []
    ident, at, segment_end = head(at)
    assert ident == 0x18538067, ('no Segment after the EBML header', hex(ident))
    while at < len(body):
        ident, content, end = head(at)
        if ident == 0x1F43B675:
            spans.append([end, content])
            at = content
            continue
        # A block belongs to the Cluster before it, whatever length that one declares.
        if ident in (0xA3, 0xA0, 0xE7):
            spans[-1][1] = end
        at = end
    return [[segment_end, at]] + spans


def case_ebml_vod_size(fixture):
    """A Matroska file and each of its Clusters are as long as they declare, also when they end with one frame."""
    streams, wrong = {}, []
    for name, seconds, audio in (('lone-keyframe', 2.04, 1.9), ('lone-audio', 1.9, 2.02), ('even', 2, 2), ('longer-audio', 2.04, 3.5)):
        media = make_media(fixture, name + '.mkv', [
            '-f', 'lavfi', '-t', str(seconds), '-i', 'testsrc2=size=320x180:rate=25',
            '-f', 'lavfi', '-t', str(audio), '-i', 'sine=frequency=440:sample_rate=48000',
            '-c:v', 'libx264', '-preset', 'veryfast', '-bf', '0', '-g', '50', '-c:a', 'aac'])
        streams[name] = {'source': str(media)}
    fixture.start(streams_override=streams)
    for stream in streams:
        tracks_of(fixture, stream)
        for extension in ('mkv', 'webm'):
            conn = http.client.HTTPConnection('127.0.0.1', fixture.http, timeout=20)
            conn.request('GET', '/%s.%s' % (stream, extension))
            response = conn.getresponse()
            assert response.status == 200, (stream, extension, response.status)
            declared = int(response.getheader('Content-Length', -1))
            try:
                body = response.read()
            except http.client.IncompleteRead as error:
                body = error.partial
            conn.close()
            spans = ebml_clusters(body)
            if declared != len(body) or any(end != last for end, last in spans):
                wrong.append((stream, extension, declared, len(body), spans))
    assert not wrong, ('Matroska sizes differ from what was sent (declared, received, [declared end, end])', wrong)
    print('PASS a VoD Matroska file and its Clusters are as long as they declare', flush=True)


def dash_segments(manifest):
    """Return {segment address: start} of a DASH manifest, and its type."""
    root = ET.fromstring(manifest)
    segments = {}
    for adaptation in root.findall('.//{*}AdaptationSet'):
        template = adaptation.find('{*}SegmentTemplate')
        for representation in adaptation.findall('{*}Representation'):
            media = template.get('media').replace('$RepresentationID$', representation.get('id'))
            at = 0
            for entry in template.find('{*}SegmentTimeline'):
                at = int(entry.get('t', at))
                for _ in range(int(entry.get('r', 0)) + 1):
                    segments[media.replace('$Time$', str(at))] = at
                    at += int(entry.get('d'))
    return segments, root.get('type')


def case_dash_growing_dvr(fixture):
    # A replica of a recording that still grows holds a window of it, whose start moves on. What a
    # manifest lists has to stay the same media for as long as the replica holds it.
    port = free_port()
    total, listed = 60, 12
    make_media(fixture, 'all.m3u8', [
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10', '-f', 'lavfi', '-i', 'sine=sample_rate=48000',
        '-t', str(total * 2), '-c:v', 'libx264', '-preset', 'ultrafast', '-bf', '0', '-g', '20', '-c:a', 'aac',
        '-hls_time', '2', '-hls_playlist_type', 'event', '-hls_flags', 'omit_endlist', '-f', 'hls'])
    lines = (fixture.root / 'all.m3u8').read_text().splitlines()
    first = next(i for i, line in enumerate(lines) if line.startswith('#EXTINF'))
    playlist = fixture.root / 'growing.m3u8'

    def publish(count):
        partial = fixture.root / 'growing.tmp'
        partial.write_text('\n'.join(lines[:first + 2 * count]) + '\n')
        partial.replace(playlist)

    publish(listed)
    replica = fixture.stream + 'replica'
    fixture.streams.update({fixture.stream, replica})
    fixture.start(streams_override={fixture.stream: {'source': str(playlist)},
                                    replica: {'source': 'dtsc://127.0.0.1:%d/%s' % (port, fixture.stream), 'DVR': 16000}},
                  extra_protocols=[{'connector': 'CMAF'}, {'connector': 'DTSC', 'interface': '127.0.0.1', 'port': port}])
    base = '/cmaf/%s/' % replica
    decode_time = lambda data: int.from_bytes(data[data.index(b'tfdt') + 8:][:8 if data[data.index(b'tfdt') + 4] else 4], 'big')

    def video():
        return next(t for t in tracks_of(fixture, replica) if t['codec'] == 'H264')

    deadline = time.monotonic() + 40
    while video()['lastms'] < listed * 2000 - 2500:
        assert time.monotonic() < deadline, 'the replica did not catch up'
        time.sleep(0.2)
    status, _, manifest = fetch(fixture, base + 'index.mpd')
    assert status == 200, ('DASH manifest unavailable', status)
    listed_first, kind = dash_segments(manifest)
    newest = sorted(listed_first, key=listed_first.get)[-2:]
    assert len({name.split('/')[0] for name in newest}) == 2, ('expected the newest segment of both tracks', newest)
    began = video()['firstms']
    served = {name: fetch(fixture, base + name) for name in newest}
    count, deadline = listed, time.monotonic() + 40
    while video()['firstms'] < began + 3000:
        assert time.monotonic() < deadline and count < total, ('the window did not move on', began, video())
        count += 1
        publish(count)
        time.sleep(1)
    print('window start', began, '->', video()['firstms'], 'type', kind, 'newest', newest, flush=True)
    wrong = []
    for name in newest:
        status, _, data = served[name]
        again, _, later = fetch(fixture, base + name)
        if status != 200 or again != 200 or data != later or abs(decode_time(data) - listed_first[name]) > 50:
            wrong.append((name, status, again, len(data or b''), len(later or b'')))
    assert not wrong, ('segments of a manifest became other media while the replica still holds them '
                       '(address, first answer, later answer, first size, later size)', wrong)
    assert kind == 'dynamic', ('a recording that still grows is announced as complete', kind)


CASES = {
    'ebml-vod-size': case_ebml_vod_size,
    'rolling-hls-tracks': case_rolling_hls_tracks,
    'hds-rewrite': case_hds_rewrite,
    'mss-live': case_mss_live,
    'srt-viewer-session': case_srt_viewer_session,
    'aac-rolling-range': case_aac_rolling_range,
    'srt-rolling-dvr': case_srt_rolling_dvr,
    'wav-track-selection': case_wav_track_selection,
    'dash-growing-dvr': case_dash_growing_dvr,
    'dash-vod-late-audio': case_dash_vod_late_audio,
    'ogg-vod': case_ogg_vod,
    'content-types': case_content_types,
    'well-known': case_well_known,
    'no-flash-player': case_no_flash_player,
    'outputs-map': case_outputs_map,
    'flac-vod': case_flac_vod,
    'cmaf-vod-av-offset': case_cmaf_vod_av_offset,
    'ogg-input': case_ogg_input,
    'flac-init-forms': case_flac_init_forms,
}

fixture = Fixture(build / 'MistController', ffmpeg)
success = False
try:
    CASES[case](fixture)
    success = True
finally:
    fixture.close(failed=not success)
