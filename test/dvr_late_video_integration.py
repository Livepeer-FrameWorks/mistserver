#!/usr/bin/env python3
"""A recording whose video starts late, or stops early, keeps all its media through a Matroska remux.

late, early-end: an RTMP publisher sends audio from the start and video from a few seconds later
(late, where the video track registers only with its first frame), or video that stops while the
audio goes on (early-end). A DVR recorder writes split TS segments with an HLS playlist, as
FrameWorks records them, and the playlist is read back as VoD by the HLS input and remuxed to
Matroska, as a DVR chapter is.

vod-gaps: a file whose video only covers the middle of it, with over 30 s of audio before and after,
is recorded to split TS segments and remuxed the same way.

The recording carries the video from its first keyframe, not from the next segment boundary, and
every segment starts its video on a keyframe. The remux keeps every audio frame: the video track
simply starts later or ends earlier. Its Matroska layout holds every cluster inside the segment, its
Cues point at clusters with their times and its Duration spans all tracks. The HLS input's header
gives every track the span the recording has.

Usage: dvr_late_video_integration.py BUILD_DIR FFMPEG FFPROBE {late,early-end,vod-gaps}
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

from controller_capacity_lifecycle_integration import Fixture, free_port, until
from rtmp_flv_publisher import Publisher, flv_tags, is_video_sequence_header

FPS, SPLIT = 10, 6
# Mode: (live, total seconds, video from, video until)
MODES = {'late': (True, 22, 4, 22), 'header-first': (True, 22, 4, 22), 'early-end': (True, 22, 0, 16), 'vod-gaps': (False, 80, 35, 45)}
# Rounding on either end: an AAC frame and a video frame at most, and the timing of a live publisher.
SLACK = 0.25


def ts_streams(path):
    """Per PID of a TS file: the stream type its PMT lists, and the PTS of each PES with whether it holds an IDR."""
    data = path.read_bytes()
    pmt_pids, types, pes = set(), {}, {}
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
                types.setdefault(((section[at + 1] & 0x1f) << 8) | section[at + 2], section[at])
                at += 5 + (((section[at + 3] & 0x0f) << 8) | section[at + 4])
        elif pid in types:
            if start:
                p = payload[9:14]
                pts = ((p[0] & 14) << 29) | (p[1] << 22) | ((p[2] & 254) << 14) | (p[3] << 7) | (p[4] >> 1)
                pes.setdefault(pid, []).append([pts, bytearray(payload[9 + payload[8]:])])
            elif pid in pes:
                pes[pid][-1][1] += payload
    return {pid: (kind, [(pts, kind == 0x1b and b'\x00\x00\x01\x65' in body) for pts, body in pes.get(pid, [])])
            for pid, kind in types.items()}


def probe_frames(ffprobe, path, env, kind):
    rows = json.loads(subprocess.run([ffprobe, '-v', 'error', '-select_streams', kind, '-show_entries',
                                      'packet=pts_time,flags', '-of', 'json', str(path)], env=env, check=True,
                                     timeout=60, stdout=subprocess.PIPE).stdout)['packets']
    return [(float(r['pts_time']), 'K' in r['flags']) for r in rows if 'pts_time' in r]


def matroska_layout(path):
    """The segment end, the file size, the Info Duration in seconds and the cue points (time, cluster position)."""
    data = path.read_bytes()

    def element(pos):
        first, length, mask = data[pos], 1, 0x80
        while not first & mask:
            mask >>= 1
            length += 1
        ident = int.from_bytes(data[pos:pos + length], 'big')
        size_first, size_length, mask = data[pos + length], 1, 0x80
        while not size_first & mask:
            mask >>= 1
            size_length += 1
        size = int.from_bytes(bytes([size_first & (mask - 1)]) + data[pos + length + 1:pos + length + size_length], 'big')
        return ident, pos + length + size_length, size

    def children(start, end):
        while start < end:
            ident, body, size = element(start)
            yield ident, body, size
            start = body + size

    _, body, size = element(0)
    segment_id, segment, segment_size = element(body + size)
    assert segment_id == 0x18538067, 'no Matroska segment after the EBML header'
    duration, cues = None, []
    for ident, body, size in children(segment, min(segment + segment_size, len(data))):
        if ident == 0x1549A966:
            for sub, at, length in children(body, body + size):
                if sub == 0x4489:
                    duration = struct.unpack('>d' if length == 8 else '>f', data[at:at + length])[0] / 1000
        elif ident == 0x1C53BB6B:
            for _, at, length in children(body, body + size):
                cue = {}
                for sub, sub_at, sub_length in children(at, at + length):
                    if sub == 0xB3:
                        cue['time'] = int.from_bytes(data[sub_at:sub_at + sub_length], 'big')
                    elif sub == 0xB7:
                        for pos_id, pos_at, pos_length in children(sub_at, sub_at + sub_length):
                            if pos_id == 0xF1:
                                cue['cluster'] = segment + int.from_bytes(data[pos_at:pos_at + pos_length], 'big')
                cues.append(cue)
    return segment + segment_size, len(data), duration, cues


def cluster_starts(path):
    """The position of every top-level Cluster element in a Matroska segment, and its timecode."""
    data = path.read_bytes()
    result = {}
    pos = data.find(b'\x1f\x43\xb6\x75')
    while pos >= 0:
        size_first = data[pos + 4]
        length, mask = 1, 0x80
        while not size_first & mask:
            mask >>= 1
            length += 1
        body = pos + 4 + length
        if data[body] == 0xE7:
            tc_length = data[body + 1] & 0x7f
            result[pos] = int.from_bytes(data[body + 2:body + 2 + tc_length], 'big')
        pos = data.find(b'\x1f\x43\xb6\x75', pos + 1)
    return result


def main():
    if os.environ.get('MIST_RUN_MEDIA_TESTS') != '1':
        print('Set MIST_RUN_MEDIA_TESTS=1 for isolated media integration', file=sys.stderr)
        return 77
    build, ffmpeg, ffprobe, mode = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4]
    live_source, total, video_from, video_until = MODES[mode]
    f = Fixture(build / 'MistController', ffmpeg)
    source_stream, vod = f.stream, f.stream + 'vod'
    success = False
    try:
        source = f.root / 'source.flv'
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'sine=frequency=440:sample_rate=44100:duration={total}',
                        '-itsoffset', str(video_from), '-f', 'lavfi',
                        '-i', f'testsrc2=size=320x180:rate={FPS}:duration={video_until - video_from}',
                        '-map', '0:a', '-map', '1:v', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p',
                        '-g', str(2 * FPS), '-bf', '0', '-c:a', 'aac', '-f', 'flv', str(source)],
                       env=f.tool_env, check=True, timeout=60)
        dvr = f.root / 'dvr'
        (dvr / 'segments').mkdir(parents=True)
        playlist = dvr / 'rec.m3u8'
        vod_playlist = dvr / 'vod.m3u8'
        port = free_port()
        f.start(streams_override={source_stream: {'source': 'push://' if live_source else str(source), 'resume': 1},
                                  vod: {'source': str(vod_playlist)}},
                extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': port}])
        f.streams.update({source_stream, vod})

        def stream_tracks(stream):
            try:
                with urllib.request.urlopen('http://127.0.0.1:%d/json_%s.js' % (f.http, stream), timeout=10) as response:
                    return json.load(response).get('meta', {}).get('tracks', {})
            except (OSError, ValueError):
                return {}

        # A DVR push as FrameWorks starts it (api_sidecar dvrTargetURI).
        target = (str(dvr / 'segments' / 'seg$segmentCounter.ts') + '?m3u8=../rec.m3u8&audio=source&video=source'
                  '&subtitle=none&meta=none&unmask=1&split=%d&append=1&noendlist=1&nounlink=1' % SPLIT)
        with (f.root / 'recording.log').open('wb') as log:
            if live_source:
                tags = flv_tags(source.read_bytes())
                if mode == 'late':
                    # The video registers with its first frame, seconds into the stream, as a late encoder's does.
                    header = next(t for t in tags if is_video_sequence_header(t))
                    tags.remove(header)
                    first = next(i for i, t in enumerate(tags) if t[0] == 9)
                    tags.insert(first, (9, tags[first][1], header[2]))
                publisher = Publisher(port, 'live', source_stream)
                sender = threading.Thread(target=publisher.send_tags, args=(tags,), daemon=True)
                sender.start()
                until(lambda: 'audio' in {t.get('type') for t in stream_tracks(source_stream).values()}, 15,
                      'the publisher did not register its audio')
                recorder = subprocess.Popen([str(build / 'MistOutHTTPTS'), '--debug', '4', '-s', source_stream, target],
                                            env=f.env, stdout=log, stderr=subprocess.STDOUT)
                f.children.append(recorder)
                if mode == 'late':
                    assert 'video' not in {t.get('type') for t in stream_tracks(source_stream).values()}, \
                        'the video registered before the recording started'
                sender.join(timeout=total + 30)
                publisher.close()
                recorder.wait(timeout=60)
            else:
                for _ in range(5):
                    subprocess.run([str(build / 'MistOutHTTPTS'), '--debug', '4', '-s', source_stream, target], env=f.env,
                                   stdout=log, stderr=subprocess.STDOUT, timeout=120)
                    if playlist.exists():
                        break
                    time.sleep(1)
        text = playlist.read_text()
        segments = [dvr / line for line in text.splitlines() if line and not line.startswith('#')]
        assert len(segments) >= 3, ('too few DVR segments', text)

        # Every segment starts its video on a keyframe, and the recording has video from the first keyframe on.
        first_video, audio_start = None, None
        for segment in segments:
            for kind, frames in ts_streams(segment).values():
                if kind == 0x1b and frames:
                    assert frames[0][1], ('a DVR segment starts its video on a non-keyframe', segment.name)
                    if first_video is None:
                        first_video = frames[0][0] / 90000
                if kind == 0x0f and frames and audio_start is None:
                    audio_start = frames[0][0] / 90000
        assert first_video is not None and audio_start is not None, ('the recording lost a media kind', text)
        recorded_offset = first_video - audio_start
        assert abs(recorded_offset - video_from) <= SLACK, (
            'the recording starts its video %.3f s after its audio, not at the first keyframe %d s in' %
            (recorded_offset, video_from))

        body = text.replace('#EXT-X-PLAYLIST-TYPE:EVENT\n', '')
        body = body.replace('#EXTM3U\n', '#EXTM3U\n#EXT-X-PLAYLIST-TYPE:VOD\n', 1)
        vod_playlist.write_text(body if '#EXT-X-ENDLIST' in body else body + '#EXT-X-ENDLIST\n')
        def remux(name, start):
            """Remuxes the recording from start seconds on and checks the media and layout of the result."""
            path = f.root / (name + '.mkv')
            options = '?video=all&audio=all&subtitle=none&meta=none' + ('&start=%d' % (start * 1000) if start else '')
            for _ in range(5):
                with (f.root / (name + '.log')).open('wb') as log:
                    subprocess.run([str(build / 'MistOutEBML'), '--debug', '4', '-s', vod, str(path) + options], env=f.env,
                                   stdout=log, stderr=subprocess.STDOUT, timeout=120)
                if path.exists() and path.stat().st_size:
                    break
                time.sleep(1)
            audio = probe_frames(ffprobe, path, f.tool_env, 'a:0')
            video = probe_frames(ffprobe, path, f.tool_env, 'v:0')
            assert audio and video, (name, 'the remux lost a media kind', len(audio), len(video))
            audio_span = audio[-1][0] - audio[0][0]
            video_span = video[-1][0] - video[0][0]
            assert audio_span >= total - start - 2 * SLACK, (name, 'the remux keeps %.3f s of audio of %d s' % (audio_span, total - start))
            assert video[0][1], (name, 'the remux starts its video on a non-keyframe')
            assert video_span >= video_until - video_from - 2 * SLACK, (
                name, 'the remux keeps %.3f s of video of %d s' % (video_span, video_until - video_from))
            offset = video[0][0] - audio[0][0]
            assert abs(offset - (video_from - start)) <= SLACK, (
                name, 'the remux puts the video %.3f s after the audio, not %d s' % (offset, video_from - start))
            # The Matroska layout matches what was written.
            segment_end, size, duration, cues = matroska_layout(path)
            assert segment_end == size, (name, 'the Matroska segment ends at byte %d of %d' % (segment_end, size))
            span = max(audio[-1][0], video[-1][0]) - min(audio[0][0], video[0][0])
            assert duration is not None and abs(duration - span) <= SLACK, (
                name, 'Matroska Duration %s s, media spans %.3f s' % (duration, span))
            clusters = cluster_starts(path)
            assert cues, (name, 'the remux has no Cues')
            for cue in cues:
                assert clusters.get(cue['cluster']) == cue['time'], (name, 'a cue does not point at a cluster with its time',
                                                                     cue, clusters.get(cue['cluster']))
            return audio_span, video_span, offset, duration, len(cues)

        audio_span, video_span, offset, duration, cue_count = remux('remux', 0)
        # The HLS input's header gives each track the span the recording has.
        tracks = stream_tracks(vod)
        header = {t['type']: (t['firstms'] / 1000, t['lastms'] / 1000) for t in tracks.values() if t.get('type') in ('audio', 'video')}
        assert set(header) == {'audio', 'video'}, ('the HLS input header lost a media kind', tracks)
        assert abs((header['video'][0] - header['audio'][0]) - video_from) <= SLACK, ('HLS input header spans', header)
        assert header['audio'][1] - header['audio'][0] >= total - 2 * SLACK, ('HLS input header spans', header)
        if mode == 'vod-gaps':
            # A range that starts in the audio before the video, on a clock that does not start at zero.
            remux('range', 20)
        success = True
        print('PASS %s video: recording video %.3f s after its audio; remux audio %.3f s, video %.3f s from %.3f s, '
              'Duration %.3f s, %d cues' % (mode, recorded_offset, audio_span, video_span, offset, duration, cue_count),
              flush=True)
    finally:
        keep = os.environ.get('MIST_KEEP_TEST_ARTIFACTS_DIR')
        if keep:
            shutil.copytree(f.root, Path(keep) / f.root.name, ignore=shutil.ignore_patterns('ipc'))
            print('Integration artifacts: %s' % (Path(keep) / f.root.name), file=sys.stderr, flush=True)
        if not success:
            for name in ('recording.log', 'remux.log', 'range.log'):
                if (f.root / name).exists():
                    print(name, (f.root / name).read_text(errors='replace')[-6000:], file=sys.stderr)
        f.close(failed=not success)
    return 0


if __name__ == '__main__':
    sys.exit(main())
