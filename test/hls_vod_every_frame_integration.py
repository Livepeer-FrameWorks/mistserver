#!/usr/bin/env python3
"""A VOD stream played over HLS delivers every frame of every track of its source.

For sources of H264 with AAC, HEVC with AAC, HEVC with MP3, AV1 with AAC, and AAC alone, this
plays every media playlist that the HLS master playlists of the TS output (/hls/) and of the
CMAF output (/cmaf/, fMP4) offer, segment by segment as a player requests them, and counts the
frames of each track against the source: the final segment holds the last frame of each track.
It does so for a client without a user agent, an iPhone and a desktop browser. HLS carries HEVC
and AV1 in fMP4 only, so a client that the TS output cannot give a video track gets the playlist
of the CMAF output, which carries it, instead of a playlist without the video.

The only tracks a client does not get are MP3 tracks that an output leaves out for a browser by
its user agent exceptions (capa "exceptions" of MistOutHLS and MistOutCMAF).

usage: hls_vod_every_frame_integration.py <build dir> <ffmpeg> [case ...]"""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.parse
import urllib.request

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
}
# (output that served the playlist, codec) -> agents it leaves that codec out for by its exceptions.
EXCLUDED = {('cmaf', 'mp3'): {'iphone', 'firefox'}, ('hls', 'mp3'): {'firefox'}}


def fetch(url, agent):
    """Returns the body and the URL it came from, after redirects."""
    request = urllib.request.Request(url, headers={'User-Agent': agent})
    with urllib.request.urlopen(request, timeout=60) as response:
        return response.read(), response.geturl()


def counted(path):
    """Frames per stream (type:codec) of a media file, as ffprobe reads its packets."""
    probe = subprocess.run([ffprobe, '-v', 'error', '-count_packets', '-show_entries',
                            'stream=codec_type,codec_name,nb_read_packets', '-of', 'json', str(path)],
                           env=fixture.tool_env, capture_output=True, text=True, timeout=120, check=True)
    result = {}
    for stream in json.loads(probe.stdout).get('streams', []):
        key = '%s:%s' % (stream['codec_type'], stream.get('codec_name'))
        result[key] = result.get(key, 0) + int(stream.get('nb_read_packets') or 0)
    return result


def media_playlists(master_url, agent):
    """The media playlists a master playlist offers (variants and renditions), and its own URL."""
    body, master_url = fetch(master_url, agent)
    text = body.decode()
    assert text.startswith('#EXTM3U'), (master_url, text)
    if '#EXT-X-ERROR' in text:
        failures.append('%s for %s is an error playlist: %s' % (master_url, agent or 'no user agent', text.strip()))
        return master_url, []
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
    return master_url, found


def played(url, agent, work):
    """Plays one VOD media playlist whole, segment by segment; returns its frames per stream."""
    body, url = fetch(url, agent)
    text = body.decode()
    assert '#EXT-X-ENDLIST' in text, ('a VOD media playlist has no end', url, text)
    joined = work / 'joined'
    with joined.open('wb') as out:
        for line in text.splitlines():
            line = line.strip()
            if line.startswith('#EXT-X-MAP:'):
                out.write(fetch(urllib.parse.urljoin(url, line.split('URI="', 1)[1].split('"', 1)[0]), agent)[0])
            elif line and not line.startswith('#'):
                out.write(fetch(urllib.parse.urljoin(url, line), agent)[0])
    frames = counted(joined)
    joined.unlink()
    return frames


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
        expected['vod' + case] = counted(source)
        print('%s source frames: %s' % (case, expected['vod' + case]), flush=True)
    fixture.start(streams_override=streams, extra_protocols=[{'connector': 'CMAF'}])
    fixture.streams.update(streams)
    work = fixture.root / 'play'
    work.mkdir()
    for stream, want in expected.items():
        for output in ('hls', 'cmaf'):
            for agent_name, agent in AGENTS.items():
                master = 'http://127.0.0.1:%d/%s/%s/index.m3u8' % (fixture.http, output, stream)
                served, playlists = media_playlists(master, agent)
                served_by = urllib.parse.urlparse(served).path.split('/')[1]
                got = {}
                for url in playlists:
                    frames = played(url, agent, work)
                    print('%s /%s/ %s: %s %s' % (stream, output, agent_name, urllib.parse.urlparse(url).path, frames),
                          flush=True)
                    for key, count in frames.items():
                        got[key] = max(got.get(key, 0), count)
                for key, count in want.items():
                    if agent_name in EXCLUDED.get((served_by, key.split(':')[1]), ()):
                        continue
                    if got.get(key) != count:
                        failures.append('%s over /%s/ (served by /%s/) for %s: %s has %s frames, the source %d' % (
                            stream, output, served_by, agent_name, key, got.get(key), count))
    assert not failures, '\n'.join(failures)
    print('PASS: every HLS media playlist of %d VOD streams plays every frame of its source' % len(expected), flush=True)
    success = True
finally:
    if not success and failures:
        print('\n'.join(failures), file=sys.stderr)
    fixture.close(failed=not success)
