#!/usr/bin/env python3
"""A VOD with packet gaps of 65.536 s or more keeps every sample at its source time in every output.

DVR recordings of a source that dropped out hold gaps of minutes between packets. DTSC stores a
part's duration in 16 bits, so such a gap wraps there. Outputs that place samples by summing part
durations must still put every sample after a gap at its source time, report the full duration,
and seek to the source frame at any time after a gap.
"""
from pathlib import Path
import json
import subprocess
import sys
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture

build, ffmpeg, ffprobe, container, target = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
# 4 s of media, a 70 s outage, 4 s of media, a 140 s outage, 4 s of media.
GAPS = ((3.995, 70), (7.995, 140))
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


try:
    base, gapped = f.root / 'base.mkv', f.root / 'gapped.mkv'
    source = f.root / ('source.' + container)
    output = f.root / ('output.' + {'mp4': 'mp4', 'mkv': 'mkv', 'hls': 'ts'}[target])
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

    f.start(streams_override={f.stream: {'source': str(source)}}, extra_protocols=[{'connector': 'HTTPTS'}])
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
        playlist = 'http://127.0.0.1:%d/hls/%s/index.m3u8' % (f.http, f.stream)
        for _ in range(3):
            uris = [line.strip() for line in fetch(playlist).decode().splitlines() if line.strip() and not line.startswith('#')]
            assert uris, 'HLS playlist contains no media'
            if not urllib.parse.urlparse(uris[0]).path.endswith('.m3u8'):
                break
            playlist = urllib.parse.urljoin(playlist, uris[0])
        output.write_bytes(b''.join(fetch(urllib.parse.urljoin(playlist, uri)) for uri in uris))

    # Each output may move the whole timeline, but no sample may move against the others: every
    # outage keeps its place and length, and the media after the last one keeps its end.
    for selector in ('v:0', 'a:0'):
        original, delivered = packets(source, selector), packets(output, selector)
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
        for seconds in (75.55, 219.55):
            want, got = frame_at(gapped, seconds), frame_at(output, seconds)
            assert want and got == want, ('seeking the %s output to %.2f s shows another frame than the source' % (target, seconds), want, got)
    success = True
    print('PASS %s -> %s: every sample keeps its source time across 70 s and 140 s outages' % (container, target), flush=True)
finally:
    f.close(failed=not success)
