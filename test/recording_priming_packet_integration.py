#!/usr/bin/env python3
"""A recording from the stream head keeps the AAC priming packet.

An MP4 file from an AAC encoder starts its audio with a priming packet that its edit list moves
before the start of the presentation. The MP4 input places it at 0 ms and the first video keyframe
about 21 ms later. A processing recording starts at the oldest video keyframe; without the priming
packet, a decoder decodes the first real audio frame without the frame it overlaps with. The
recording must hold every audio packet of the source.
"""
import json
from pathlib import Path
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, until

SECONDS = 12

build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.streams.add(f.stream)
success = False


def audio_packets(path):
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', 'a', '-show_packets',
                                                '-show_entries', 'packet=pts_time', '-of', 'json', str(path)],
                                               env=f.tool_env, timeout=60))
    return [float(packet['pts_time']) for packet in probe.get('packets', []) if 'pts_time' in packet]


try:
    source = f.root / 'source.mp4'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=24', '-f', 'lavfi',
                    '-i', 'sine=frequency=440:sample_rate=48000', '-t', str(SECONDS), '-c:v', 'libx264', '-preset',
                    'ultrafast', '-bf', '0', '-g', '24', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-movflags', '+faststart',
                    str(source)], check=True, env=f.tool_env, timeout=60)
    ladder = [{'process': 'AV', 'codec': 'H264', 'resolution': 'x120', 'bitrate': 200000,
               'track_select': 'video=maxbps&audio=none&subtitle=none&meta=none', 'accel': 'sw', 'preset': 'ultrafast',
               'gopsize': 24, 'restart_type': 'disabled'}]
    f.start(streams_override={f.stream: {'source': str(source), 'process_controlled_realtime': True, 'realtime_speed': 1,
                                         'processes': ladder}})
    with (f.root / 'input.log').open('wb') as log:
        f.children.append(subprocess.Popen([str(build / 'MistInMP4'), '-g', '4', '-r', '-s', f.stream, str(source)],
                                           env=f.env, stdout=log, stderr=subprocess.STDOUT))
    until(lambda: 'VoD metadata has' in (f.root / 'input.log').read_text(errors='replace'), 15, 'the input never started')
    recording = f.root / 'recording.mkv'
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', f.stream,
                                   str(recording) + '?video=all&audio=all&subtitle=none&meta=none'],
                                  env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(output)
    status = output.wait(timeout=SECONDS + 60)
    assert status == 0, ('the recording did not end cleanly', status)
    expected, recorded = audio_packets(source), audio_packets(recording)
    print('source: %d audio packets from %.3f s; recording: %d from %.3f s' %
          (len(expected), expected[0], len(recorded), recorded[0] if recorded else -1), flush=True)
    assert len(recorded) == len(expected), ('the recording must keep every audio packet of the source, the AAC priming '
                                            'packet included', len(expected), len(recorded))
    print('PASS a recording from the stream head keeps the AAC priming packet', flush=True)
    success = True
finally:
    if not success:
        for name in ('output.log', 'input.log'):
            if (f.root / name).exists():
                print(name + '\n' + (f.root / name).read_text(errors='replace')[-6000:], file=sys.stderr)
    f.close(failed=not success)
