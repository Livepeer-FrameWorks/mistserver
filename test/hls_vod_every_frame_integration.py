#!/usr/bin/env python3
"""A VOD stream played over HLS and DASH delivers every frame of every track of its source.

For sources of H264 with AAC, HEVC with AAC, HEVC with MP3, AV1 with AAC, and AAC alone, this
plays every media playlist that the HLS master playlists of the TS output (/hls/) and of the
CMAF output (/cmaf/, fMP4, also muxed) offer, and every representation of the CMAF output's DASH
manifest (also muxed), segment by segment as a player requests them, and counts the frames of
each track against the source: the final segment holds the last frame of each track. It does so
for a client without a user agent, an iPhone, Firefox and Chrome. HLS carries HEVC and AV1 in
fMP4 only, so a client that the TS output cannot give a video track gets the playlist of the CMAF
output, which carries it, instead of a playlist without the video.

A track a client does not get is named in the master playlist or manifest. The only such tracks
are MP3 tracks in fMP4 for clients that cannot play MP3 in fMP4 (Chrome's Media Source
Extensions take MP3 only as audio/mpeg, and Safari is not known to), which the CMAF output's user
agent exceptions leave out.

The durations a playlist lists add up to the presentation duration of the media it carries, of
its video if it has video (RFC 8216bis section 3: "use values for a single media type, preferring
video media over audio"), to within a frame.

usage: hls_vod_every_frame_integration.py <build dir> <ffmpeg> [case ...]"""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ElementTree

from controller_capacity_lifecycle_integration import Fixture

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
ffprobe = str(Path(ffmpeg).with_name('ffprobe'))
if not Path(ffprobe).exists():
    ffprobe = shutil.which('ffprobe')
SECONDS, RATE, GOP = 6, 24, 48
VIDEO = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=%d' % RATE]
AUDIO = ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000']
X265 = ['-c:v', 'libx265', '-g', str(GOP), '-x265-params', 'log-level=error:scenecut=0']
CASES = {
    'h264aac': VIDEO + AUDIO + ['-c:v', 'libx264', '-bf', '2', '-g', str(GOP), '-keyint_min', str(GOP), '-c:a', 'aac'],
    'hevcaac': VIDEO + AUDIO + X265 + ['-c:a', 'aac'],
    'hevcmp3': VIDEO + AUDIO + X265 + ['-c:a', 'libmp3lame'],
    'av1aac': VIDEO + AUDIO + ['-c:v', 'libsvtav1', '-g', str(GOP), '-preset', '12', '-c:a', 'aac'],
    'aac': AUDIO + ['-c:a', 'aac'],
}
selected = sys.argv[3:] or list(CASES)
AGENTS = {
    'none': '',
    'iphone': 'Mozilla/5.0 (iPhone; CPU iPhone OS 17_0 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) '
              'Version/17.0 Mobile/15E148 Safari/604.1',
    'firefox': 'Mozilla/5.0 (X11; Linux x86_64; rv:128.0) Gecko/20100101 Firefox/128.0',
    'chrome': 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36',
}
# Each way to play: the URL path of its manifest, and the clients it is played for.
WAYS = {
    'hls': ('/hls/%s/index.m3u8', list(AGENTS)),
    'cmaf': ('/cmaf/%s/index.m3u8', list(AGENTS)),
    'cmaf-muxed': ('/cmaf/%s/index.m3u8?packaging=muxed', ['none']),
    'dash': ('/cmaf/%s/index.mpd', list(AGENTS)),
    'dash-muxed': ('/cmaf/%s/index.mpd?packaging=muxed', ['none']),
}
# (output that served the manifest, codec) -> clients it may leave that codec out for, if it names it.
OMITTED = {('cmaf', 'mp3'): {'iphone', 'chrome'}}


def fetch(url, agent):
    """Returns the body and the URL it came from, after redirects."""
    request = urllib.request.Request(url, headers={'User-Agent': agent})
    with urllib.request.urlopen(request, timeout=60) as response:
        return response.read(), response.geturl()


def probed(path):
    """Per stream (type:codec) of a media file: its frame count and the span of its presentation."""
    probe = subprocess.run([ffprobe, '-v', 'error', '-show_entries', 'stream=index,codec_type,codec_name:'
                            'packet=stream_index,pts_time,duration_time', '-of', 'json', str(path)],
                           env=fixture.tool_env, capture_output=True, text=True, timeout=120, check=True)
    data = json.loads(probe.stdout)
    keys = {stream['index']: '%s:%s' % (stream['codec_type'], stream.get('codec_name'))
            for stream in data.get('streams', [])}
    frames, starts, ends = {}, {}, {}
    for packet in data.get('packets', []):
        key = keys[packet['stream_index']]
        frames[key] = frames.get(key, 0) + 1
        if packet.get('pts_time') not in (None, 'N/A'):
            start = float(packet['pts_time'])
            starts[key] = min(starts.get(key, start), start)
            ends[key] = max(ends.get(key, 0), start + float(packet.get('duration_time') or 0))
    return frames, {key: ends[key] - starts[key] for key in starts}


def hls_media(master_url, agent):
    """The media playlists a master playlist offers, the URL that served it and its text."""
    body, master_url = fetch(master_url, agent)
    text = body.decode()
    found = []
    for line in text.splitlines():
        line = line.strip()
        uri = None
        if line.startswith('#EXT-X-MEDIA:') and 'URI="' in line:
            uri = line.split('URI="', 1)[1].split('"', 1)[0]
        elif line and not line.startswith('#'):
            uri = line
        if uri:
            target = urllib.parse.urljoin(master_url, uri)
            if target not in found:
                found.append(target)
    return master_url, text, found


def hls_play(url, agent):
    """Plays one VOD media playlist; returns the URLs of its segments (init first) and its duration."""
    body, url = fetch(url, agent)
    text = body.decode()
    assert '#EXT-X-ENDLIST' in text, ('a VOD media playlist has no end', url, text)
    segments, listed = [], 0.0
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('#EXT-X-MAP:'):
            segments.append(urllib.parse.urljoin(url, line.split('URI="', 1)[1].split('"', 1)[0]))
        elif line.startswith('#EXTINF:'):
            listed += float(line[len('#EXTINF:'):].split(',', 1)[0])
        elif line and not line.startswith('#'):
            segments.append(urllib.parse.urljoin(url, line))
    return segments, listed


def dash_media(mpd_url, agent):
    """Every representation of a static MPD: its segment URLs (init first) and its listed duration."""
    body, mpd_url = fetch(mpd_url, agent)
    text = body.decode()
    root = ElementTree.fromstring(body)
    ns = {'d': 'urn:mpeg:dash:schema:mpd:2011'}
    found = []
    for adaptation in root.iterfind('.//d:AdaptationSet', ns):
        for representation in adaptation.iterfind('d:Representation', ns):
            template = representation.find('d:SegmentTemplate', ns)
            if template is None:
                template = adaptation.find('d:SegmentTemplate', ns)
            scale = float(template.get('timescale', '1'))
            rid = representation.get('id')
            urls = [urllib.parse.urljoin(mpd_url, template.get('initialization').replace('$RepresentationID$', rid))]
            time, listed = 0, 0
            for entry in template.iterfind('d:SegmentTimeline/d:S', ns):
                time = int(entry.get('t', time))
                for _ in range(int(entry.get('r', '0')) + 1):
                    media = template.get('media').replace('$RepresentationID$', rid).replace('$Time$', str(time))
                    urls.append(urllib.parse.urljoin(mpd_url, media))
                    time += int(entry.get('d'))
                    listed += int(entry.get('d'))
            found.append((urls, listed / scale))
    return mpd_url, text, found


def joined(urls, agent, work):
    """Fetches segments into one file; returns its frames and spans, and the segments that failed."""
    path = work / 'joined'
    failed = []
    with path.open('wb') as out:
        for url in urls:
            try:
                out.write(fetch(url, agent)[0])
            except urllib.error.HTTPError as refused:
                failed.append('%s: %d %s' % (urllib.parse.urlparse(url).path, refused.code, refused.reason))
    frames, spans = probed(path)
    path.unlink()
    return frames, spans, failed


def preferred(frames):
    for kind in ('video', 'audio'):
        keys = [key for key in frames if key.startswith(kind + ':')]
        if keys:
            return keys[0]
    return None


fixture = Fixture(build / 'MistController', ffmpeg)
success = False
failures = []
try:
    sources = fixture.root / 'sources'
    sources.mkdir()
    streams = {}
    expected = {}
    for case in selected:
        source = sources / (case + '.mkv')
        subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y', *CASES[case], '-t', str(SECONDS),
                        str(source)], env=fixture.tool_env, check=True, timeout=180)
        streams['vod' + case] = {'source': str(source)}
        expected['vod' + case] = probed(source)[0]
        print('%s source frames: %s' % (case, expected['vod' + case]), flush=True)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'CMAF'}])
    fixture.streams.update(streams)
    work = fixture.root / 'play'
    work.mkdir()
    for stream, want in expected.items():
        for way, (path, agents) in WAYS.items():
            for agent_name in agents:
                agent = AGENTS[agent_name]
                what = '%s over %s for %s' % (stream, way, agent_name)
                url = 'http://127.0.0.1:%d' % fixture.http + path % stream
                if way.startswith('dash'):
                    served, text, media = dash_media(url, agent)
                else:
                    served, text, playlists = hls_media(url, agent)
                    if '#EXT-X-ERROR' in text:
                        failures.append('%s: the master playlist is an error: %s' % (what, text.strip()))
                    media = [hls_play(playlist, agent) for playlist in playlists]
                served_by = urllib.parse.urlparse(served).path.split('/')[1]
                got = {}
                for urls, listed in media:
                    frames, spans, failed = joined(urls, agent, work)
                    print('%s: %s %s, %d segments, %.3f s listed, spans %s%s' % (
                        what, urllib.parse.urlparse(urls[-1]).path.rsplit('/', 1)[0], frames, len(urls), listed,
                        {k: round(v, 3) for k, v in spans.items()}, (', failed: %s' % failed) if failed else ''),
                        flush=True)
                    if failed:
                        failures.append('%s: segments failed: %s' % (what, failed))
                    for key, count in frames.items():
                        got[key] = max(got.get(key, 0), count)
                    key = preferred(frames)
                    rate = RATE if key and key.startswith('video') else 48000 / 1152
                    if key and abs(listed - spans[key]) > 1.0 / rate + 0.005:
                        failures.append('%s: the playlist lists %.3f s, its %s presents %.3f s' % (
                            what, listed, key, spans[key]))
                for key, count in want.items():
                    if got.get(key) == count:
                        continue
                    codec = key.split(':')[1]
                    named = re.search(r'NOTE: Track \d+ \(%s\)' % re.escape(codec), text, re.IGNORECASE)
                    if got.get(key) is None and agent_name in OMITTED.get((served_by, codec), ()) and named:
                        continue
                    failures.append('%s (served by /%s/): %s has %s frames, the source %d%s' % (
                        what, served_by, key, got.get(key), count,
                        '' if got.get(key) or named else ', and the manifest does not name it'))
    assert not failures, '\n'.join(failures)
    print('PASS: every HLS and DASH rendition of %d VOD streams plays every frame of its source' % len(expected),
          flush=True)
    success = True
finally:
    if not success and failures:
        print('\n'.join(failures), file=sys.stderr)
    fixture.close(failed=not success)
