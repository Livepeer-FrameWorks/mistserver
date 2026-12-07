#!/usr/bin/env python3
"""The FFMPEG process encodes a rendition, with or without layers, and only where ffmpeg may run.

A file stream runs in real time with one FFMPEG process that encodes an H264 rendition:
  plain    the source alone, without a configured size. The rendition must appear in the stream.
  resized  as plain, with a configured resolution of 160x90. The rendition must have that size; the
           size of the source is only what a configuration without one gets.
  overlay  the source with an image layer whose path is about 900 bytes long, far past the
           255 bytes the command builder once copied it into. The rendition must appear, which
           ffmpeg can only make from the whole path.
  refused  MIST_ALLOWED_COMMANDS does not list ffmpeg. The process must not start ffmpeg.
"""
import contextlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, process_table, until

SECONDS = 30

mode = sys.argv[1]
build, ffmpeg = Path(sys.argv[2]).resolve(), sys.argv[3]
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.env['PATH'] = str(Path(ffmpeg).resolve().parent) + os.pathsep + f.env.get('PATH', '')
if mode == 'refused':
    f.env['MIST_ALLOWED_COMMANDS'] = 'touch'
else:
    f.env.pop('MIST_ALLOWED_COMMANDS', None)
f.streams.add(f.stream)
success = False


def log():
    """The controller's log and that of the input, whose buffer starts the process."""
    paths = (f.root / 'mist.log', f.root / 'input.log')
    return ''.join(path.read_text(errors='replace') for path in paths if path.exists())


def rendition():
    """The video tracks of the stream beside the source, once there are any."""
    try:
        with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (f.http, f.stream), timeout=5) as response:
            info = json.load(response)
    except (OSError, ValueError):
        return None
    tracks = (info.get('meta') or {}).get('tracks') or {}
    video = [(name, t.get('width'), t.get('height')) for name, t in tracks.items() if t.get('type') == 'video']
    return video if len(video) > 1 else None


def resized():
    """The video tracks of the stream once one has the configured size of the rendition."""
    video = rendition()
    return video if video and any((width, height) == (160, 90) for _, width, height in video) else None


def encoders():
    """The ffmpeg processes started for this fixture."""
    found = []
    expected = ('TMP=' + f.env['TMP']).encode()
    for pid in process_table():
        with contextlib.suppress(OSError):
            if Path('/proc/%d/comm' % pid).read_text().strip() != 'ffmpeg':
                continue
            if expected in Path('/proc/%d/environ' % pid).read_bytes().split(b'\0'):
                found.append(pid)
    return found


try:
    source = f.root / 'source.mp4'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=24', '-t', str(SECONDS),
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-bf', '0', '-g', '24', '-pix_fmt', 'yuv420p',
                    '-movflags', '+faststart', str(source)], check=True, env=f.tool_env, timeout=60)
    encode = {'process': 'FFMPEG', 'x-LSP-kind': 'video', 'codec': 'H264', 'preset': 'ultrafast',
              'track_select': 'video=maxbps&audio=none&subtitle=none&meta=none', 'restart_type': 'disabled'}
    if mode != 'plain':
        encode['resolution'] = '160x90'
    layer = None
    if mode == 'overlay':
        # ffmpeg reads image files by names of at most 1023 bytes.
        folder = f.root.joinpath(*['layer%02d' % n + 'x' * 200 for n in range(4)])
        folder.mkdir(parents=True)
        layer = folder / 'overlay.png'
        assert 800 < len(str(layer)) < 1000, len(str(layer))
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=c=red:s=32x32', '-frames:v', '1',
                        str(layer)], check=True, env=f.tool_env, timeout=30)
        encode['sources'] = [{'src': '-'}, {'src': str(layer), 'width': 32, 'height': 32, 'x': 4, 'y': 4}]
    f.start(streams_override={f.stream: {'source': str(source), 'processes': [encode]}})
    with (f.root / 'input.log').open('wb') as input_log:
        f.children.append(subprocess.Popen([str(build / 'MistInMP4'), '-r', '-s', f.stream, str(source)], env=f.env,
                                           stdout=input_log, stderr=subprocess.STDOUT))
    until(lambda: 'MistProcFFMPEG' in log(), 20, 'the FFMPEG process never started')
    if mode == 'refused':
        until(lambda: "MIST_ALLOWED_COMMANDS does not list 'ffmpeg'" in log(), 15,
              'the FFMPEG process did not refuse to run ffmpeg')
        time.sleep(3)
        assert not encoders(), 'ffmpeg runs although MIST_ALLOWED_COMMANDS does not list it'
        assert not rendition(), 'a rendition appeared although ffmpeg may not run'
        print('PASS the FFMPEG process does not run ffmpeg where it is not allowed', flush=True)
    elif mode == 'resized':
        found = until(rendition, 20, 'the rendition of the FFMPEG process never appeared')
        with contextlib.suppress(AssertionError):
            found = until(resized, 10, '')
        assert resized(), ('the rendition does not have its configured size of 160x90', found)
        print('PASS the FFMPEG process encodes its rendition at the configured size: %s' % (found,), flush=True)
    else:
        found = until(rendition, 20, 'the rendition of the FFMPEG process never appeared')
        print('PASS the FFMPEG process encodes its %s rendition: %s' % (mode, found), flush=True)
    success = True
finally:
    if not success:
        print('\n'.join(line[-600:] for line in log().splitlines()
                        if 'FFMPEG' in line or 'ffmpeg' in line or 'Proc' in line)[-12000:], file=sys.stderr)
    f.close(failed=not success)
