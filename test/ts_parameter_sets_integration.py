#!/usr/bin/env python3
"""A TS recording of H264 that repeats only one parameter set on its keyframes still plays as video.

Some encoders put only the PPS, or only the SPS, in front of each IDR frame and send the other one
only in the sequence header. A TS writer gives a keyframe the parameter sets of the track's init data
unless the keyframe carries them itself; a keyframe carrying only one of them must still get both,
or a reader of the TS, such as an HLS input over recorded DVR segments, never sees an SPS and a PPS
together, cannot set up the video track and plays the recording as audio only.

Usage: ts_parameter_sets_integration.py BUILD_DIR FFMPEG FFPROBE {pps,sps}
"""
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_ports import free_port

SECONDS, FPS = 6, 10


def run(command, **kwargs):
    kwargs.setdefault('check', True)
    return subprocess.run([str(v) for v in command], timeout=kwargs.pop('timeout', 60), **kwargs)


def repeat_one_parameter_set(source, target, which):
    """Copies an FLV, putting the PPS (or the SPS) of its sequence header in front of every IDR frame."""
    data = source.read_bytes()
    out = bytearray(data[:13])
    pos, inband, keyframes = 13, None, 0
    while pos + 11 <= len(data):
        kind, size = data[pos], int.from_bytes(data[pos + 1:pos + 4], 'big')
        header, body = bytearray(data[pos:pos + 11]), data[pos + 11:pos + 11 + size]
        if kind == 9 and body[0] & 0x0f == 7:
            if body[1] == 0:
                avcc = body[5:]
                sps_len = int.from_bytes(avcc[6:8], 'big')
                sps = avcc[8:8 + sps_len]
                pps_at = 8 + sps_len + 1
                pps = avcc[pps_at + 2:pps_at + 2 + int.from_bytes(avcc[pps_at:pps_at + 2], 'big')]
                inband = pps if which == 'pps' else sps
            elif body[1] == 1 and body[0] >> 4 == 1:
                body = body[:5] + struct.pack('>I', len(inband)) + inband + body[5:]
                keyframes += 1
        header[1:4] = len(body).to_bytes(3, 'big')
        out += header + body + struct.pack('>I', 11 + len(body))
        pos += 11 + size + 4
    assert keyframes >= SECONDS, ('too few keyframes to repeat parameter sets on', keyframes)
    target.write_bytes(out)


def h264_elementary_stream(ts):
    """The H264 elementary stream of a TS file: the payloads of the PID its PMT lists as H264."""
    data = ts.read_bytes()
    pmt_pids, video_pid, stream = set(), None, bytearray()
    for pos in range(0, len(data) - 187, 188):
        packet = data[pos:pos + 188]
        pid, start = ((packet[1] & 0x1f) << 8) | packet[2], packet[1] & 0x40
        payload_at = 4 + (1 + packet[4] if packet[3] & 0x20 else 0)
        if not packet[3] & 0x10 or payload_at >= 188:
            continue
        payload = packet[payload_at:]
        if pid == 0 and start:
            section = payload[1 + payload[0]:]
            for at in range(8, 3 + (((section[1] & 0x0f) << 8) | section[2]) - 4, 4):
                if (section[at] << 8) | section[at + 1]:
                    pmt_pids.add(((section[at + 2] & 0x1f) << 8) | section[at + 3])
        elif pid in pmt_pids and start:
            section = payload[1 + payload[0]:]
            end = 3 + (((section[1] & 0x0f) << 8) | section[2]) - 4
            at = 12 + (((section[10] & 0x0f) << 8) | section[11])
            while at + 5 <= end:
                if section[at] == 0x1b:
                    video_pid = ((section[at + 1] & 0x1f) << 8) | section[at + 2]
                at += 5 + (((section[at + 3] & 0x0f) << 8) | section[at + 4])
        elif pid == video_pid:
            if start:
                payload = payload[9 + payload[8]:]
            stream += payload
    assert video_pid is not None, 'the recording has no H264 stream in its PMT'
    return bytes(stream)


def nal_types_before_idrs(stream):
    """For every IDR slice of an H264 elementary stream, the NAL unit types since the slice before it."""
    seen, result, pos = set(), [], 0
    while True:
        pos = stream.find(b'\x00\x00\x01', pos)
        if pos < 0 or pos + 3 >= len(stream):
            return result
        nal = stream[pos + 3] & 0x1f
        if nal == 5:
            result.append(seen)
            seen = set()
        elif nal == 1:
            seen = set()
        else:
            seen.add(nal)
        pos += 3


def main():
    if os.environ.get('MIST_RUN_MEDIA_TESTS') != '1':
        print('Set MIST_RUN_MEDIA_TESTS=1 for isolated media integration', file=sys.stderr)
        return 77
    build, ffmpeg, ffprobe, which = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4]
    work = Path(tempfile.mkdtemp(prefix='mist-ts-parameter-sets-'))
    tool_env = dict(os.environ)
    tool_env.pop('LD_LIBRARY_PATH', None)
    tool_env.pop('DYLD_LIBRARY_PATH', None)
    env = dict(os.environ, TMP=str(work / 'ipc'), MIST_CONTROL='1', UDP_API='udp://127.0.0.1:0')
    (work / 'ipc').mkdir()
    source_stream, playback_stream = 'tsps' + which + str(os.getpid()), 'tspsplay' + which + str(os.getpid())
    controller = None
    success = False
    try:
        plain = work / 'plain.flv'
        run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'testsrc2=size=320x180:rate={FPS}:duration={SECONDS}',
             '-f', 'lavfi', '-i', f'sine=frequency=440:sample_rate=44100:duration={SECONDS}', '-c:v', 'libx264',
             '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-g', str(FPS), '-bf', '0', '-c:a', 'aac', plain],
            env=tool_env)
        source = work / 'source.flv'
        repeat_one_parameter_set(plain, source, which)
        recording = work / 'recording.ts'
        playlist = work / 'recording.m3u8'
        streams = {source_stream: {'name': source_stream, 'source': str(source)},
                   playback_stream: {'name': playback_stream, 'source': str(playlist)}}
        config = {'config': {'debug': 4, 'protocols': [], 'controller': {'interface': '127.0.0.1', 'port': free_port()},
                             'sessionInputMode': 15, 'sessionOutputMode': 15, 'sessionStreamInfoMode': 1,
                             'sessionUnspecifiedMode': 0, 'sessionViewerMode': 14, 'tknMode': 15},
                  'streams': streams}
        (work / 'config.json').write_text(json.dumps(config))
        log = work / 'controller.log'
        controller = subprocess.Popen([str(build / 'MistController'), '-c', str(work / 'config.json'), '-C', 'r', '-L',
                                       str(log)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                                      start_new_session=True)
        until = time.monotonic() + 20
        while not (log.exists() and 'Controller started' in log.read_text(errors='replace')):
            assert time.monotonic() < until and controller.poll() is None, 'controller did not start'
            time.sleep(0.05)

        def record(binary, stream, target, name):
            # An output that starts before the stream configuration is registered gives up at once.
            for _ in range(5):
                with (work / (name + '.log')).open('wb') as output:
                    run([build / binary, '--debug', '4', '-s', stream, target], env=env, stdout=output,
                        stderr=subprocess.STDOUT, timeout=120, check=False)
                if Path(target.split('?')[0]).exists() and Path(target.split('?')[0]).stat().st_size:
                    return
                time.sleep(1)
            raise AssertionError(name + ' recorded nothing: ' + (work / (name + '.log')).read_text(errors='replace')[-3000:])

        # The tracks a DVR recording selects.
        record('MistOutHTTPTS', source_stream, str(recording) + '?audio=source&video=source&subtitle=none&meta=none',
               'recording')
        befores = nal_types_before_idrs(h264_elementary_stream(recording))
        assert len(befores) >= SECONDS, ('the recording lost keyframes', len(befores))
        missing = [i for i, nals in enumerate(befores) if not {7, 8} <= nals]
        assert not missing, (which, 'keyframes without both an SPS and a PPS in front of them', missing, befores)

        playlist.write_text('#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-TARGETDURATION:%d\n'
                            '#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PROGRAM-DATE-TIME:2026-12-19T19:18:58.000Z\n'
                            '#EXTINF:%d.000,\nrecording.ts\n#EXT-X-ENDLIST\n' % (SECONDS, SECONDS))
        remux = work / 'remux.mkv'
        record('MistOutEBML', playback_stream, str(remux) + '?video=all&audio=all&subtitle=none&meta=none', 'remux')
        probe = json.loads(run([ffprobe, '-v', 'error', '-count_frames', '-show_streams', '-of', 'json', remux],
                               stdout=subprocess.PIPE, env=tool_env).stdout)
        video = [s for s in probe['streams'] if s['codec_type'] == 'video']
        assert len(video) == 1 and video[0]['codec_name'] == 'h264' and video[0]['height'] == 180, (which, probe)
        assert int(video[0].get('nb_read_frames', 0)) >= (SECONDS - 1) * FPS, (which, video[0])
        assert any(s['codec_type'] == 'audio' for s in probe['streams']), (which, probe)
        success = True
        print(f'PASS a TS recording of H264 repeating only its {which.upper()} plays back with video', flush=True)
    finally:
        if controller:
            for stream in (source_stream, playback_stream):
                subprocess.run([str(build / 'MistUtilNuke'), stream], env=env, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=10)
            if controller.poll() is None:
                os.killpg(controller.pid, signal.SIGINT)
                try:
                    controller.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    os.killpg(controller.pid, signal.SIGKILL)
                    controller.wait()
        if success and os.environ.get('MIST_KEEP_TEST_ARTIFACTS') != '1':
            shutil.rmtree(work)
        else:
            print(f'Integration artifacts: {work}', file=sys.stderr, flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
