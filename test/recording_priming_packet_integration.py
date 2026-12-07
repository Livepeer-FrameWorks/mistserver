#!/usr/bin/env python3
"""A recording from the stream head keeps the AAC priming packet.

An MP4 file from an AAC encoder starts its audio with a priming packet that its edit list moves
before the start of the presentation. The MP4 input places it at 0 ms and the first video keyframe
about 21 ms later. A processing recording starts at the oldest video keyframe; without the priming
packet, a decoder decodes the first real audio frame without the frame it overlaps with. The
recording must hold every audio packet of the source.

With "delay" the recording must also declare the priming as its Matroska CodecDelay, so players
skip the priming samples, and present its audio from the start of the video. With "mp4" an MP4
recording skips the priming through its edit list. With "mkv-input" Mist reads the Matroska
recording back with the priming as its track's codec delay.
"""
import json
from pathlib import Path
import subprocess
import sys
import urllib.request
from controller_capacity_lifecycle_integration import Fixture, until

SECONDS = 12

build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
mode = sys.argv[4] if len(sys.argv) > 4 else 'packets'
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.streams.add(f.stream)
success = False


def audio_packets(path):
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', 'a', '-show_packets',
                                                '-show_entries', 'packet=pts_time', '-of', 'json', str(path)],
                                               env=f.tool_env, timeout=60))
    return [float(packet['pts_time']) for packet in probe.get('packets', []) if 'pts_time' in packet]


def codec_delays(path):
    """The values of every Matroska CodecDelay element (ID 0x56AA) in the file, in nanoseconds."""
    data = path.read_bytes()
    found = []
    at = data.find(b'\x56\xaa')
    while at >= 0:
        size_byte = data[at + 2] if at + 2 < len(data) else 0
        # A one-byte size (0x81-0x88) and an unsigned integer of that many bytes.
        if 0x81 <= size_byte <= 0x88:
            length = size_byte & 0x7f
            found.append(int.from_bytes(data[at + 3:at + 3 + length], 'big'))
        at = data.find(b'\x56\xaa', at + 1)
    return found


def probe_start(path, stream):
    """The initial padding a player skips, and the times of the first two packets, of a stream."""
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', stream, '-show_entries',
                                                'stream=initial_padding,sample_rate:packet=pts_time', '-read_intervals',
                                                '%+#2', '-of', 'json', str(path)], env=f.tool_env, timeout=60))
    info = (probe.get('streams') or [{}])[0]
    return int(info.get('initial_padding', 0)), int(info.get('sample_rate', 0) or 0), [
        float(p['pts_time']) for p in probe.get('packets', []) if 'pts_time' in p]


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
    recording = f.root / ('recording.mp4' if mode == 'mp4' else 'recording.mkv')
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / ('MistOutMP4' if mode == 'mp4' else 'MistOutEBML')), '-s', f.stream,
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
    if mode == 'delay':
        # The source's edit list starts its audio this far into the first packet: the priming.
        priming_ns = round(-expected[0] * 1e9)
        delays = codec_delays(recording)
        padding, rate, audio = probe_start(recording, 'a')
        _, _, video = probe_start(recording, 'v')
        priming_samples = round(priming_ns * rate / 1e9)
        print('priming %d ns (%d samples); CodecDelay elements %s; ffprobe: padding %d samples, audio packets at %s, '
              'video at %s' % (priming_ns, priming_samples, delays, padding, audio, video), flush=True)
        assert any(abs(d - priming_ns) < 100000 for d in delays), (
            'the recording does not declare the AAC priming as its CodecDelay', priming_ns, delays)
        assert padding == priming_samples, ('players are not told to skip the priming samples', padding, priming_samples)
        # The priming packet comes first; the first audio a player keeps plays with the first video.
        assert len(audio) == 2 and video and abs(audio[1] - video[0]) < 0.002, (
            'with the priming skipped, the audio must start with the video', audio, video)
        print('PASS a Matroska recording declares the AAC codec delay', flush=True)
    if mode == 'mp4':
        priming = -expected[0]
        _, _, audio = probe_start(recording, 'a')
        _, _, video = probe_start(recording, 'v')
        print('priming %.4f s; ffprobe: audio packets at %s, video at %s' % (priming, audio, video), flush=True)
        # The edit list starts presenting after the priming: the priming packet is before zero.
        assert len(audio) == 2 and abs(audio[0] + priming) < 0.002, (
            'the MP4 recording does not skip the AAC priming in its edit list', priming, audio)
        assert video and abs(audio[1] - video[0]) < 0.002, ('with the priming skipped, the audio must start with the video',
                                                            audio, video)
        # The edit list skips exactly the priming samples, not what a millisecond clock rounds them to.
        first = json.loads(subprocess.check_output(
            [ffprobe, '-v', 'error', '-select_streams', 'a', '-show_packets', '-read_intervals', '%+#1',
             '-show_entries', 'packet=pts_time:packet_side_data=skip_samples', '-of', 'json', str(recording)],
            env=f.tool_env, timeout=60)).get('packets', [{}])[0]
        skipped = sum(int(d.get('skip_samples', 0)) for d in first.get('side_data_list', []))
        rate = probe_start(source, 'a')[1]
        priming_samples = round(priming * rate)
        print('first audio packet: %s; skipped %d of %d priming samples' % (first, skipped, priming_samples), flush=True)
        assert skipped == priming_samples, ('the MP4 edit list does not trim exactly the priming samples', skipped,
                                            priming_samples)
        print('PASS an MP4 recording skips the AAC priming in its edit list', flush=True)
    if mode == 'mkv-input':
        # The recording read back by Mist keeps the priming it declares.
        name = f.stream + 'reread'
        f.request({'addstream': {name: {'source': str(recording)}}})
        f.streams.add(name)

        def priming_ns():
            try:
                with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (f.http, name), timeout=10) as answer:
                    info = json.load(answer)
            except (OSError, ValueError):
                return None
            tracks = (info.get('meta') or {}).get('tracks') or {}
            return [t.get('codecdelay', 0) for t in tracks.values() if t.get('type') == 'audio'] or None

        delays = until(priming_ns, 30, 'the recording read back has no audio track')
        print('read back: audio codec delays %s ns' % delays, flush=True)
        assert any(abs(d - round(-expected[0] * 1e9)) < 100000 for d in delays), (
            'Matroska input dropped the AAC priming its CodecDelay declares', delays)
        print('PASS Matroska input keeps the AAC codec delay as the track priming', flush=True)
    success = True
finally:
    if not success:
        for name in ('output.log', 'input.log'):
            if (f.root / name).exists():
                print(name + '\n' + (f.root / name).read_text(errors='replace')[-6000:], file=sys.stderr)
    f.close(failed=not success)
