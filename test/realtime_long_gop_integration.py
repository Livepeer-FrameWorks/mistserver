#!/usr/bin/env python3
"""A file played as a simulated live stream keeps every frame of every GOP.

Live data pages only start at a keyframe. The source has a GOP that leaves its page partly
filled, a GOP that fits a default page but not the space that is left, and a GOP larger than a
default page. The recording must hold the source's frames, unchanged and at their own times.

MIST_LONG_GOP_HTTP=1 reads the source from an HTTP server that supports ranges, and
MIST_LONG_GOP_AUDIO=1 adds an audio track that must be recorded completely as well.

MIST_LONG_GOP_PIPE=1 reads Matroska from standard input instead. That source has no known size, so
its largest GOP does not fit its page: a recording that misses those frames must fail.
"""
import http.server
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import threading
from controller_capacity_lifecycle_integration import Fixture, until

PAGE = 40 * 1024 * 1024  # DEFAULT_DATA_PAGE_SIZE
FLIP = 8 * 1024 * 1024  # FLIP_DATA_PAGE_SIZE
RATE = 24

build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
codec = os.environ.get('MIST_LONG_GOP_CODEC', 'h264')
container = os.environ.get('MIST_LONG_GOP_CONTAINER', 'mp4')
over_http = os.environ.get('MIST_LONG_GOP_HTTP') == '1'
with_audio = os.environ.get('MIST_LONG_GOP_AUDIO') == '1'
piped = os.environ.get('MIST_LONG_GOP_PIPE') == '1'
transport = container in ('ts', 'm2ts')
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False


def serve(path):
    """Serve one file with range support. Returns its URL and the list of requests and bytes sent."""
    size, served = path.stat().st_size, []

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *_):
            pass

        def do_HEAD(self):
            self.reply(False)

        def do_GET(self):
            self.reply(True)

        def reply(self, body):
            match = re.fullmatch(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
            begin = int(match.group(1)) if match else 0
            end = min(int(match.group(2)) if match and match.group(2) else size - 1, size - 1)
            if begin >= size:
                self.send_response(416)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            entry = [self.command, begin, 0]
            served.append(entry)
            self.send_response(206 if match else 200)
            self.send_header('Accept-Ranges', 'bytes')
            self.send_header('Content-Length', str(end - begin + 1))
            if match:
                self.send_header('Content-Range', 'bytes %d-%d/%d' % (begin, end, size))
            self.end_headers()
            if not body:
                return
            try:
                with path.open('rb') as media:
                    media.seek(begin)
                    left = end - begin + 1
                    while left:
                        data = media.read(min(left, 65536))
                        self.wfile.write(data)
                        entry[2] += len(data)
                        left -= len(data)
            except OSError:
                self.close_connection = True  # The reader seeked away or finished.

    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return 'http://127.0.0.1:%d/%s' % (server.server_address[1], path.name), served


def packets(path, stream='v:0'):
    probe = json.loads(subprocess.check_output(
        [ffprobe, '-v', 'error', '-select_streams', stream, '-show_packets', '-show_data_hash', 'md5', '-of', 'json',
         str(path)], env=f.tool_env, timeout=120))
    return probe['packets']


try:
    # Uncompressible noise makes every frame about the same size. Scale the GOP lengths to the
    # frame size measured from a short sample instead of assuming an encoder's output.
    encoders = {'h264': ['-c:v', 'libx264', '-preset', 'ultrafast', '-qp', '8', '-bf', '0', '-sc_threshold', '0'],
                'av1': ['-c:v', 'libsvtav1', '-preset', '12', '-crf', '4', '-svtav1-params', 'pred-struct=1:scd=0']}
    picture = 'color=gray:size=1280x720:rate=%d,noise=alls=100:allf=t' % RATE

    def encode(path, frames, keyframes):
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', picture,
                        *(['-f', 'lavfi', '-i', 'sine=sample_rate=48000', '-c:a', 'aac', '-t', '%.6f' % (frames / RATE)] if with_audio else []),
                        '-frames:v', str(frames),
                        *encoders[codec], '-pix_fmt', 'yuv420p', '-g', '9999',
                        '-force_key_frames', ','.join('%.6f' % (frame / RATE) for frame in keyframes),
                        *(['-movflags', '+faststart'] if container == 'mp4' else []), str(path)], check=True, env=f.tool_env, timeout=240)

    sample = f.root / ('sample.' + container)
    encode(sample, 24, [0])
    frame_size = sum(int(p['size']) for p in packets(sample)) // 24
    first, second, third = (int(size * 1024 * 1024 / frame_size) for size in (6, 37.5, 58))
    source = f.root / ('source.' + container)
    encode(source, first + second + third, [0, first, first + second])

    expected = packets(source)
    gops = []
    for packet in expected:
        if 'K' in packet['flags']:
            gops.append(0)
        gops[-1] += int(packet['size'])
    assert len(gops) == 3, ('the fixture must have three GOPs', gops)
    assert gops[0] < FLIP, ('the first GOP must not cause a page flip by itself', gops)
    assert gops[1] < PAGE - 65536 and gops[0] + gops[1] > PAGE, ('the second GOP must only fit an empty page', gops)
    assert gops[2] > PAGE, ('the third GOP must not fit a default page', gops)

    location, served = serve(source) if over_http else ('-' if piped else str(source), [])
    f.start(streams_override={f.stream: {'source': location, 'process_controlled_realtime': True,
                                         'realtime_speed': 1, 'processes': []}})
    with (f.root / 'input.log').open('wb') as log:
        connector = 'MistInMP4' if container in ('mp4', 'mov') else 'MistInTS' if transport else 'MistInEBML'
        child = subprocess.Popen([str(build / connector), '-g', '4', '-r', '-s', f.stream, location],
                                 stdin=source.open('rb') if piped else None, cwd=f.root, env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(child)
    until(lambda: 'VoD metadata has' in (f.root / 'input.log').read_text(errors='replace'),
          60 if transport else 15, 'the realtime input never initialized its buffer')
    recording = f.root / 'recording.mkv'
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', f.stream,
                                   str(recording) + '?video=all&audio=%s&subtitle=none&meta=none' % ('all' if with_audio else 'none')],
                                  env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(output)
        try:
            finished = output.wait(timeout=45) == 0
        except subprocess.TimeoutExpired:
            finished = False
            output.terminate()
            output.wait(timeout=10)

    dropped = (f.root / 'input.log').read_text(errors='replace').count('exceeds size')
    if piped:
        ended = (f.root / 'output.log').read_text(errors='replace')
        assert dropped, 'the largest GOP fit its page, so this source does not test a refused frame'
        assert not finished and 'Logging unclean exit reason: a frame of the source did not fit' in ended, (
            'a recording without %d refused frames ended as complete' % dropped, finished)
        assert not recording.exists(), 'the incomplete recording was kept'
        success = True
        print('PASS a recording without %d refused frames failed' % dropped, flush=True)
        sys.exit(0)
    recorded = packets(recording)
    wanted = [(round(float(p['pts_time']) * 1000), p['data_hash']) for p in expected]
    got = [(round(float(p['pts_time']) * 1000), p['data_hash']) for p in recorded]
    if transport or with_audio:
        # Transport streams start later than zero, and so does video next to audio with a priming frame.
        wanted, got = ([(time - track[0][0], digest) for time, digest in track] for track in (wanted, got))
    if transport:
        # Transport streams carry Annex B frames, so only their times can be compared. These can round differently.
        wanted = [(time, time) for time, _ in wanted]
        times = {time + step: time for time, _ in wanted for step in (-1, 0, 1)}
        got = [(time, times.get(time, -1)) for time, _ in got]
    by_hash = {digest: time for time, digest in got}
    missing = [index for index, (_, digest) in enumerate(wanted) if digest not in by_hash]
    detail = 'GOP bytes %s, %d source frames, %d recorded, %d missing (first %s, last %s), %d frames refused by a page' % (
        gops, len(wanted), len(got), len(missing), missing[:1], missing[-1:], dropped)
    assert not dropped and not missing and len(got) == len(wanted), detail + ', recording finished: %s' % finished
    assert finished, 'the recording kept every frame but did not finish'
    shifted = [(index, a[0], b[0]) for index, (a, b) in enumerate(zip(wanted, got))
               if a[1] != b[1] or abs(a[0] - b[0]) > 1]
    assert not shifted, ('frames reordered or at the wrong time', shifted[:5])
    if with_audio:
        audio = len(packets(source, 'a:0')), len(packets(recording, 'a:0'))
        # The AAC encoder's priming frame lies before the start of the media and is not recorded.
        assert audio[0] > 1 and audio[0] - 1 <= audio[1] <= audio[0], ('audio frames in the source and the recording', audio)
        detail += ', %d audio frames' % audio[1]
    if over_http:
        assert served, 'the source was not read over HTTP'
        detail += ', %d bytes of a %d byte source sent in %d requests' % (
            sum(entry[2] for entry in served), source.stat().st_size, len(served))
    success = True
    print('PASS %s %s: %s' % (container, codec, detail), flush=True)
finally:
    if not success:
        for name in ('input.log', 'output.log'):
            path = f.root / name
            if path.exists():
                print(name + '\n' + path.read_text(errors='replace')[-3000:], file=sys.stderr)
    f.close(failed=not success)
