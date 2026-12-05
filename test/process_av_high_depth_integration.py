#!/usr/bin/env python3
"""HEVC sources become 8-bit 4:2:0 renditions, whatever their bit depth and chroma format.

An upload in HEVC Main 10 (yuv420p10le), HEVC 4:2:2 (yuv422p10le) or 8-bit HEVC goes through one
MistProcAV per rendition: one scaled, and one at the source's own size that names no resolution.
Each has to come out as 8-bit 4:2:0 H.264 or AV1 with every frame of the source, in software and
through the device this host has (VideoToolbox, whose decoder keeps 10-bit and 4:2:2 frames on the
device).

usage: process_av_high_depth_integration.py <build dir> <ffmpeg> <ffprobe> <8bit|main10|422> <sw|hw> [H264|AV1]
"""
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from test_ports import free_port

# case: (source size, pixel format, seconds, height of the scaled rendition)
CASES = {
    'main10': ('640x360', 'yuv420p10le', 4, 180),
    '422': ('640x360', 'yuv422p10le', 4, 180),
    '8bit': ('640x360', 'yuv420p', 4, 180),
}
# The ffprobe codec name of each output codec.
OUTPUTS = {'H264': 'h264', 'AV1': 'av1'}
RATE = 25


def run(command, **kwargs):
    return subprocess.run([str(v) for v in command], check=True, timeout=kwargs.pop('timeout', 120), **kwargs)


def wait_for(predicate, what, deadline=30):
    until = time.monotonic() + deadline
    while time.monotonic() < until:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError('timed out waiting for ' + what)


def main():
    if os.environ.get('MIST_RUN_MEDIA_TESTS') != '1':
        print('Set MIST_RUN_MEDIA_TESTS=1 for isolated media integration', file=sys.stderr)
        return 77
    build, ffmpeg, ffprobe, case, backend = Path(sys.argv[1]).resolve(), *sys.argv[2:6]
    output = sys.argv[6] if len(sys.argv) > 6 else 'H264'
    size, pix_fmt, seconds, scaled = CASES[case]
    if backend == 'hw' and sys.platform != 'darwin':
        print('VideoToolbox is macOS only', file=sys.stderr)
        return 77
    encoders = subprocess.run([ffmpeg, '-hide_banner', '-encoders'], capture_output=True, text=True, timeout=30).stdout
    if 'libx265' not in encoders:
        print('ffmpeg lacks the libx265 encoder required for the fixture', file=sys.stderr)
        return 77

    work = Path(tempfile.mkdtemp(prefix='mist-high-depth-'))
    env = dict(os.environ, TMP=str(work / 'ipc'), MIST_CONTROL='1', PATH=str(build) + os.pathsep + os.environ['PATH'],
               UDP_API='udp://127.0.0.1:0')
    Path(env['TMP']).mkdir()
    stream = 'highdepth' + str(os.getpid())
    children = []
    controller = None
    success = False
    try:
        source = work / 'source.mp4'
        made = subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                               'testsrc2=size=%s:rate=%d:duration=%d' % (size, RATE, seconds),
                               '-c:v', 'libx265', '-preset', 'ultrafast', '-x265-params', 'log-level=error',
                               '-pix_fmt', pix_fmt, '-g', str(RATE), '-bf', '2', '-tag:v', 'hvc1',
                               '-movflags', '+faststart', str(source)], capture_output=True, text=True, timeout=300)
        if made.returncode:
            # A libx265 without its 10-bit or 4:2:2 profiles cannot make the fixture.
            print('ffmpeg cannot encode %s HEVC: %s' % (pix_fmt, made.stderr[-400:]), file=sys.stderr)
            return 77
        probed = json.loads(run([ffprobe, '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries',
                                 'stream=codec_name,pix_fmt,width,height,nb_read_packets', '-of', 'json', source],
                                stdout=subprocess.PIPE).stdout)['streams'][0]
        assert probed['codec_name'] == 'hevc' and probed['pix_fmt'] == pix_fmt, probed
        frames = int(probed['nb_read_packets'])
        assert frames == RATE * seconds, probed

        source_height = int(size.split('x')[1])
        processes = []
        # The rendition at the source's own size names no resolution: its frames are only converted.
        for height in (scaled, None):
            process = {'process': 'AV', 'x-LSP-kind': 'video', 'codec': output, 'accel': backend, 'gopsize': 1000,
                       'track_select': 'video=maxbps&audio=none&subtitle=none&meta=none', 'bitrate': 400000,
                       'restart_type': 'disabled'}
            if height:
                process['resolution'] = 'x%d' % height
            if backend == 'sw' and output == 'H264':
                process['preset'] = 'ultrafast'
            processes.append(process)
        expected = sorted([scaled, source_height])
        api_port = free_port()
        config = {'account': {'test': {'password': '098f6bcd4621d373cade4e832627b4f6'}},
                  'config': {'debug': 4, 'device_discovery': False, 'protocols': [],
                             'controller': {'interface': '127.0.0.1', 'port': api_port, 'username': None},
                             'sessionInputMode': 15, 'sessionOutputMode': 15, 'sessionStreamInfoMode': 1,
                             'sessionUnspecifiedMode': 0, 'sessionViewerMode': 14, 'tknMode': 15, 'triggers': {}},
                  'streams': {stream: {'name': stream, 'source': str(source), 'process_controlled_realtime': True,
                                       'processes': processes}}}
        (work / 'config.json').write_text(json.dumps(config))
        log = work / 'controller.log'
        controller = subprocess.Popen([str(build / 'MistController'), '-c', str(work / 'config.json'), '-C', 'r', '-L', str(log)],
                                      env=env)
        wait_for(lambda: log.exists() and 'Controller started' in log.read_text(errors='replace'), 'the test controller')
        with (work / 'input.log').open('wb') as input_log:
            children.append(subprocess.Popen([str(build / 'MistInMP4'), '--debug', '4', '-r', '-s', stream, str(source)],
                                             env=env, stdout=input_log, stderr=subprocess.STDOUT))
            wait_for(lambda: 'Input started' in (work / 'input.log').read_text(errors='replace'), 'the processing input')
            recording = work / 'recording.mkv'
            with (work / 'output.log').open('wb') as output_log:
                recorded = subprocess.run([str(build / 'MistOutEBML'), '--debug', '4', '-s', stream,
                                           str(recording) + '?video=all&audio=none&subtitle=none&meta=none'],
                                          env=env, stdout=output_log, stderr=subprocess.STDOUT, timeout=240)
        assert recorded.returncode == 0 and recording.exists(), \
            ('the recording failed', (work / 'output.log').read_text(errors='replace')[-3000:])

        streams = json.loads(run([ffprobe, '-v', 'error', '-count_packets', '-show_entries',
                                  'stream=index,codec_name,pix_fmt,profile,width,height,nb_read_packets', '-of', 'json',
                                  recording], stdout=subprocess.PIPE).stdout)['streams']
        renditions = [s for s in streams if s['codec_name'] == OUTPUTS[output]]
        assert sorted(s['height'] for s in renditions) == expected, ('the recording does not hold every rendition', streams)
        for rendition in renditions:
            assert rendition['pix_fmt'] == 'yuv420p', ('a rendition is not 8-bit 4:2:0', rendition)
            assert int(rendition['nb_read_packets']) == frames, \
                ('a rendition has %s of the %d frames of its source' % (rendition['nb_read_packets'], frames), rendition)
        originals = [s for s in streams if s['codec_name'] == 'hevc']
        assert len(originals) == 1 and int(originals[0]['nb_read_packets']) == frames, ('the source track is not whole', streams)
        # Every frame of every rendition decodes.
        for rendition in renditions:
            decoded = subprocess.run([ffmpeg, '-v', 'error', '-i', str(recording), '-map', '0:%d' % rendition['index'],
                                      '-f', 'null', '-'], capture_output=True, text=True, timeout=120)
            assert decoded.returncode == 0 and not decoded.stderr.strip(), \
                ('a rendition does not decode', rendition, decoded.stderr[-1000:])
        success = True
        print('PASS %s HEVC %s (%s): %s as 8-bit 4:2:0 %s, %d frames each' %
              (case, pix_fmt, backend, ', '.join('%dp' % h for h in expected), output, frames), flush=True)
        return 0
    finally:
        if controller:
            subprocess.run([str(build / 'MistUtilNuke'), stream], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=10)
        for child in children:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
        if controller and controller.poll() is None:
            controller.send_signal(signal.SIGINT)
            try:
                controller.wait(timeout=10)
            except subprocess.TimeoutExpired:
                controller.kill()
                controller.wait()
        if success and os.environ.get('MIST_KEEP_TEST_ARTIFACTS') != '1':
            shutil.rmtree(work)
        else:
            print('Integration artifacts: %s' % work, file=sys.stderr, flush=True)
            for name in ('controller.log', 'input.log', 'output.log'):
                path = work / name
                if path.exists():
                    lines = [line for line in path.read_text(errors='replace').splitlines()
                             if any(word in line for word in ('FAIL', 'ERROR', 'WARN', 'exit reason', 'MistProcAV'))]
                    print('--- %s\n%s' % (name, '\n'.join(lines[-40:])), file=sys.stderr, flush=True)


if __name__ == '__main__':
    sys.exit(main())
