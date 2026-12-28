#!/usr/bin/env python3
"""A VOD with packet gaps of 65.536 s or more keeps every sample at its source time in every output.

DVR recordings of a source that dropped out hold gaps of minutes between packets. Outputs that place
samples by summing part durations must put every sample after a gap at its source time, report the
full duration, and seek to the source frame at any time after a gap. The input reads the source's
DTSH header, which an input of this build writes first, or of the build given as the last argument:
a header of a build that stores 16-bit part durations holds such gaps modulo 65536.

Usage: vod_long_gap_integration.py <build> <ffmpeg> <ffprobe> <mkv|ts> <mp4|mkv|hls|cmaf> [header build]
"""
from pathlib import Path
import json
import re
import subprocess
import sys
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture

build, ffmpeg, ffprobe, container, target = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]
header_build = Path(sys.argv[6]).resolve() if len(sys.argv) > 6 else build
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
# 4 s of media, a 70 s outage, 4 s of media, a 300 s outage, 4 s of media.
GAPS = ((3.995, 70), (7.995, 300))
SPAN = 12 + sum(gap for _, gap in GAPS)


def packets(path, selector):
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', selector, '-show_packets',
                                                '-of', 'json', str(path)], env=f.tool_env, text=True, timeout=60))
    return sorted(float(p['pts_time']) for p in probe['packets'] if 'pts_time' in p)


def file_format(path):
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-show_format', '-of', 'json', str(path)],
                                               env=f.tool_env, text=True, timeout=60))
    return probe['format']


def frame_at(path, seconds):
    """The MD5 of the frame a player shows after seeking the file to this time after its first video frame."""
    start = float(file_format(path).get('start_time', 0))
    seek = seconds + packets(path, 'v:0')[0] - start
    out = subprocess.run([ffmpeg, '-v', 'error', '-ss', '%.3f' % seek, '-i', str(path), '-map', '0:v:0',
                          '-frames:v', '1', '-f', 'framemd5', '-'], env=f.tool_env, capture_output=True, text=True,
                         timeout=60)
    lines = [line for line in out.stdout.splitlines() if line and not line.startswith('#')]
    return lines[-1].split(',')[-1].strip() if lines else None


def outages(times):
    """Each gap of more than a second between packets: its start after the first packet, and its length."""
    return [(a - times[0], b - a) for a, b in zip(times, times[1:]) if b - a > 1]


def fetch(url):
    with urllib.request.urlopen(url, timeout=60) as response:
        assert response.status == 200, ('request refused', url, response.status)
        return response.read()


def media_playlists(url):
    """The media playlists a playlist leads to, each as its URL and text."""
    text = fetch(url).decode()
    uris = [line.strip() for line in text.splitlines() if line.strip() and not line.startswith('#')]
    # Renditions, as the audio of a CMAF playlist, are listed in the URI of their EXT-X-MEDIA tag.
    uris += re.findall(r'#EXT-X-MEDIA:.*URI="([^"]+)"', text)
    assert uris, ('playlist contains no media', url)
    if not urllib.parse.urlparse(uris[0]).path.endswith('.m3u8'):
        return [(url, text)]
    return [playlist for uri in uris for playlist in media_playlists(urllib.parse.urljoin(url, uri))]


def segments(url, text):
    """The (start, URL) of each segment of a media playlist, its start summed from the EXTINF before it."""
    start, result = 0.0, []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('#EXTINF:'):
            duration = float(line[8:].split(',')[0])
        elif line and not line.startswith('#'):
            result.append((start, urllib.parse.urljoin(url, line)))
            start += duration
    return result


def first_packet(path, selector):
    times = packets(path, selector)
    return times[0] if times else None


try:
    base, gapped = f.root / 'base.mkv', f.root / 'gapped.mkv'
    source = f.root / ('source.' + container)
    output = f.root / ('output.' + {'mp4': 'mp4', 'mkv': 'mkv', 'hls': 'ts', 'cmaf': 'mp4'}[target])
    # The file each track of the output is in: CMAF serves every track in its own playlist.
    outputs = {'v:0': output, 'a:0': output}
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10:duration=12',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=12', '-c:v', 'libx264',
                    '-threads', '1', '-preset', 'veryfast', '-bf', '0', '-g', '10',
                    '-x264-params', 'keyint=10:min-keyint=10:scenecut=0', '-c:a', 'aac', str(base)],
                   env=f.tool_env, check=True, timeout=60)
    shift = '+'.join('gte(TS*TB\\,%s)*%d' % gap for gap in GAPS)
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', str(base), '-map', '0', '-c', 'copy',
                    '-bsf', 'setts=ts=TS+(%s)/TB' % shift, str(gapped)], env=f.tool_env, check=True, timeout=60)
    if container == 'mkv':
        source = gapped
    else:
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', str(gapped), '-map', '0', '-c', 'copy', str(source)],
                       env=f.tool_env, check=True, timeout=60)
    source_video = packets(source, 'v:0')
    steps = sorted(b - a for a, b in zip(source_video, source_video[1:]))
    assert steps[-1] > 139 and steps[-2] > 69, ('fixture lacks its outages', steps[-3:])

    f.start(streams_override={f.stream: {'source': str(source)}}, extra_protocols=[{'connector': 'HTTPTS'}, {'connector': 'CMAF'}])
    # Written while the controller runs, before anything requests the stream, so the input of the stream reads it.
    header = Path(str(source) + '.dtsh')
    log = f.root / 'header.log'
    # The input of another build loads that build's library through its run path.
    header_env = dict(f.env) if header_build == build else {k: v for k, v in f.env.items() if 'LIBRARY_PATH' not in k}
    with log.open('wb') as out:
        code = subprocess.run([str(header_build / {'mkv': 'MistInEBML', 'ts': 'MistInTS'}[container]), '-H', '-s', f.stream + 'header', str(source)], env=header_env,
                              stdout=out, stderr=subprocess.STDOUT, timeout=60).returncode
    assert code == 0 and header.exists(), ('writing the header failed', code, log.read_text(errors='replace')[-3000:])
    if target == 'mp4':
        log = f.root / 'recording.log'
        with log.open('wb') as out:
            code = subprocess.run([str(build / 'MistOutMP4'), '-s', f.stream, str(output) + '?video=all&audio=all&subtitle=none&meta=none'],
                                  env=f.env, stdout=out, stderr=subprocess.STDOUT, timeout=60).returncode
        assert code == 0, ('MP4 recording failed', code, log.read_text(errors='replace')[-3000:])
    elif target == 'mkv':
        # rate=0 sends at full speed: by default the HTTP output paces playback, outages included, in real time.
        output.write_bytes(fetch('http://127.0.0.1:%d/%s.mkv?rate=0' % (f.http, f.stream)))
    else:
        # A player seeks a segmented output by the EXTINF durations: every segment must start at the
        # time they sum to, including the segments after an outage.
        folder = {'hls': 'hls', 'cmaf': 'cmaf'}[target]
        playlists = media_playlists('http://127.0.0.1:%d/%s/%s/index.m3u8' % (f.http, folder, f.stream))
        outputs = {}
        for number, (url, text) in enumerate(playlists):
            init = b''
            found = re.search(r'#EXT-X-MAP:URI="([^"]+)"', text)
            if found:
                init = fetch(urllib.parse.urljoin(url, found.group(1)))
            parts = [(start, fetch(uri)) for start, uri in segments(url, text)]
            path = f.root / ('output-%d.%s' % (number, 'mp4' if init else 'ts'))
            path.write_bytes(init + b''.join(data for _, data in parts))
            kinds = [selector for selector in ('v:0', 'a:0') if first_packet(path, selector) is not None]
            for selector in kinds:
                outputs.setdefault(selector, path)
            selector = kinds[0]
            zero = first_packet(path, selector)
            for index, (start, data) in enumerate(parts):
                piece = f.root / ('segment.%s' % ('mp4' if init else 'ts'))
                piece.write_bytes(init + data)
                begins = first_packet(piece, selector)
                assert begins is not None and abs((begins - zero) - start) < 0.25, (
                    '%s segment %d of %s starts at %s s, its playlist places it at %.3f s' % (target, index, url,
                    None if begins is None else '%.3f' % (begins - zero), start))
        assert set(outputs) == {'v:0', 'a:0'}, ('%s output lacks a track' % target, outputs)

    logs = ''.join((f.root / name).read_text(errors='replace') for name in ('controller.log', 'mist.log') if (f.root / name).exists())
    for refusal in ('Updating wrong version header', 'regenerating', 'Overwriting outdated DTSH'):
        assert refusal not in logs, ('the input did not use the header file', refusal)

    # Each output may move the whole timeline, but no sample may move against the others: every
    # outage keeps its place and length, and the media after the last one keeps its end.
    for selector in ('v:0', 'a:0'):
        original, delivered = packets(source, selector), packets(outputs[selector], selector)
        assert len(delivered) >= 0.95 * len(original), (selector, 'output lost media', len(original), len(delivered))
        want, got = outages(original), outages(delivered)
        assert len(got) == len(want) and all(abs(a[0] - b[0]) < 0.15 and abs(a[1] - b[1]) < 0.15 for a, b in zip(want, got)), (
            '%s outages (start, length) differ from the source' % selector, container, target, want, got)
        assert abs((delivered[-1] - delivered[0]) - (original[-1] - original[0])) < 0.25, (
            '%s media spans %.3f s, the source %.3f s' % (selector, delivered[-1] - delivered[0], original[-1] - original[0]),
            container, target)
    if target in ('mp4', 'mkv'):
        got = float(file_format(output)['duration'])
        assert abs(got - SPAN) < 0.5, ('%s output lasts %.3f s, the source spans %.3f s' % (target, got, SPAN))
        # Halfway between frames, so a few milliseconds of container start offset cannot pick a neighbour.
        # The Matroska source is the reference: seeking a TS file without an index is not frame exact.
        for seconds in (75.55, 379.55):
            want, got = frame_at(gapped, seconds), frame_at(output, seconds)
            assert want and got == want, ('seeking the %s output to %.2f s shows another frame than the source' % (target, seconds), want, got)
    success = True
    print('PASS %s -> %s: every sample keeps its source time across 70 s and 300 s outages, header by %s' % (
        container, target, header_build), flush=True)
finally:
    f.close(failed=not success)
