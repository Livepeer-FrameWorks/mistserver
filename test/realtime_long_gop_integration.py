#!/usr/bin/env python3
"""A file played as a simulated live stream keeps every frame of every GOP.

Live data pages only start at a keyframe. The source has a GOP that leaves its page partly
filled, a GOP that fits a default page but not the space that is left, and a GOP larger than a
default page. The recording must hold the source's frames, unchanged and at their own times.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, until

PAGE = 40 * 1024 * 1024  # DEFAULT_DATA_PAGE_SIZE
FLIP = 8 * 1024 * 1024  # FLIP_DATA_PAGE_SIZE
RATE = 24

build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
codec = os.environ.get('MIST_LONG_GOP_CODEC', 'h264')
container = os.environ.get('MIST_LONG_GOP_CONTAINER', 'mp4')
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False


def packets(path):
    probe = json.loads(subprocess.check_output(
        [ffprobe, '-v', 'error', '-select_streams', 'v:0', '-show_packets', '-show_data_hash', 'md5', '-of', 'json',
         str(path)], env=f.tool_env, timeout=120))
    return probe['packets']


try:
    # Uncompressible noise makes every frame about the same size. Scale the GOP lengths to the
    # frame size measured from a short sample instead of assuming an encoder's output.
    encoders = {'h264': ['-c:v', 'libx264', '-preset', 'ultrafast', '-qp', '8', '-bf', '0', '-sc_threshold', '0'],
                'av1': ['-c:v', 'libsvtav1', '-preset', '12', '-crf', '4', '-svtav1-params', 'pred-struct=1:scd=0']}
    picture = 'color=gray:size=1280x720:rate=%d,noise=alls=100:allf=t' % RATE

    def encode(path, frames, keyframes):
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', picture, '-frames:v', str(frames),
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

    f.start(streams_override={f.stream: {'source': str(source), 'process_controlled_realtime': True,
                                         'realtime_speed': 1, 'processes': []}})
    with (f.root / 'input.log').open('wb') as log:
        child = subprocess.Popen([str(build / ('MistInMP4' if container == 'mp4' else 'MistInEBML')), '-g', '4', '-r', '-s', f.stream, str(source)],
                                 env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(child)
    until(lambda: 'VoD metadata has' in (f.root / 'input.log').read_text(errors='replace'),
          15, 'the realtime input never initialized its buffer')
    recording = f.root / 'recording.mkv'
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', f.stream,
                                   str(recording) + '?video=all&audio=none&subtitle=none&meta=none'],
                                  env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(output)
        try:
            finished = output.wait(timeout=45) == 0
        except subprocess.TimeoutExpired:
            finished = False
            output.terminate()
            output.wait(timeout=10)

    recorded = packets(recording)
    wanted = [(round(float(p['pts_time']) * 1000), p['data_hash']) for p in expected]
    got = [(round(float(p['pts_time']) * 1000), p['data_hash']) for p in recorded]
    dropped = (f.root / 'input.log').read_text(errors='replace').count('exceeds size')
    by_hash = {digest: time for time, digest in got}
    missing = [index for index, (_, digest) in enumerate(wanted) if digest not in by_hash]
    detail = 'GOP bytes %s, %d source frames, %d recorded, %d missing (first %s, last %s), %d frames refused by a page' % (
        gops, len(wanted), len(got), len(missing), missing[:1], missing[-1:], dropped)
    assert not dropped and not missing and len(got) == len(wanted), detail + ', recording finished: %s' % finished
    assert finished, 'the recording kept every frame but did not finish'
    shifted = [(index, a[0], b[0]) for index, (a, b) in enumerate(zip(wanted, got))
               if a[1] != b[1] or abs(a[0] - b[0]) > 1]
    assert not shifted, ('frames reordered or at the wrong time', shifted[:5])
    success = True
    print('PASS %s %s: %s' % (container, codec, detail), flush=True)
finally:
    if not success:
        for name in ('input.log', 'output.log'):
            path = f.root / name
            if path.exists():
                print(name + '\n' + path.read_text(errors='replace')[-3000:], file=sys.stderr)
    f.close(failed=not success)
