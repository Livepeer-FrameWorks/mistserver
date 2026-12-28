#!/usr/bin/env python3
"""Binaries of two builds share the metadata of a live stream whose timestamps jump 70 s, as during a rolling update.

A rolling update replaces the controller while the inputs, buffers and outputs of the previous build
keep running, so processes of both builds read and write the same track pages. The previous build
stores part durations in 16 bits, this one in 24 bits. Each direction runs a live push, buffered and
written by one build, and recordings by the other build that are in progress while the writer grows
the part tables of its tracks. Every recording keeps the outage at its place and length.

Usage: part_layout_mixed_build_integration.py <build> <ffmpeg> <ffprobe> [previous build]
The previous build is the last argument or MIST_PREVIOUS_BUILD; without one the test is skipped.
"""
from pathlib import Path
import json
import os
import signal
import struct
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

build, ffmpeg, ffprobe = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
previous = sys.argv[4] if len(sys.argv) > 4 else os.environ.get('MIST_PREVIOUS_BUILD', '')
if not previous:
    print('SKIP: no previous build given')
    sys.exit(77)
previous = Path(previous).resolve()
# 25 s of media, a 70 s outage, 25 s of media: the audio track holds more parts than a new track
# page has room for, so its writer grows its part table while the recordings run.
BEFORE, GAP, AFTER = 25, 70, 25


def packets(path, selector, env):
    probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', selector, '-show_packets',
                                                '-of', 'json', str(path)], env=env, text=True, timeout=60))
    return sorted(float(p['pts_time']) for p in probe['packets'] if 'pts_time' in p)


def outages(times):
    return [b - a for a, b in zip(times, times[1:]) if b - a > 1]


def rax_fields(page, base):
    """The fields of the RelAccX structure at base: name -> (type, size, offset in its record), and its data offset."""
    field, end = page[base + 1], struct.unpack_from('<H', page, base + 26)[0]
    fields, data = {}, 0
    while field < end:
        size_byte = page[base + field]
        name_len, type_len = size_byte >> 3, size_byte & 7
        name = page[base + field + 1:base + field + 1 + name_len].decode()
        kind = page[base + field + 1 + name_len]
        at = base + field + 2 + name_len
        if type_len == 1:
            size = (kind & 0x0F) + 1 if kind & 0xF0 in (0x10, 0x20) else 16 << (kind & 0x0F)
        else:
            size = {2: lambda: page[at], 3: lambda: struct.unpack_from('<H', page, at)[0],
                    4: lambda: int.from_bytes(page[at:at + 3], 'big'), 5: lambda: struct.unpack_from('<I', page, at)[0]}[type_len]()
        fields[name] = (kind, size, data)
        data += size
        field += name_len + type_len + 1
    return fields, end


def part_duration_widths(stream):
    """The width in bytes of the part duration field of each track page of the stream."""
    widths = {}
    for path in Path('/dev/shm').glob('MstTrak%s@*' % stream):
        try:
            page = path.read_bytes()
            track, data = rax_fields(page, 0)
            if 'parts' not in track:
                continue
            parts, _ = rax_fields(page, data + track['parts'][2])
            widths[path.name] = parts['duration'][1]
        except (OSError, KeyError, IndexError, struct.error):
            continue
    return widths


def run(writer, reader, width):
    f = Fixture(writer / 'MistController', ffmpeg)
    # Each binary loads the library of its own build through its run path; the library path a test
    # runner sets is that of one build only.
    f.env.pop('LD_LIBRARY_PATH', None)
    f.env.pop('DYLD_LIBRARY_PATH', None)
    success = False
    try:
        base, source = f.root / 'base.mkv', f.root / 'source.mkv'
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=%d' % (BEFORE + AFTER),
                        '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=%d' % (BEFORE + AFTER),
                        '-c:v', 'libx264', '-threads', '1', '-preset', 'veryfast', '-bf', '0', '-g', '25',
                        '-x264-params', 'keyint=25:min-keyint=25:scenecut=0', '-c:a', 'aac', str(base)],
                       env=f.tool_env, check=True, timeout=120)
        shift = 'setts=ts=TS+gte(TS*TB\\,%s)*%d/TB' % (BEFORE - 0.01, GAP)
        subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', str(base), '-map', '0', '-c', 'copy', '-bsf', shift, str(source)],
                       env=f.tool_env, check=True, timeout=60)
        port = free_port()
        f.start(streams_override={f.stream: {'source': 'push://', 'DVR': 900000}},
                extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': port, 'debug': 5}])
        # The push runs in real time without the outage, which is in its timestamps only: a live input
        # or recording that receives nothing for long ends, whatever the layout of its metadata.
        push = subprocess.Popen([ffmpeg, '-v', 'error', '-re', '-i', str(base), '-c', 'copy', '-bsf', shift, '-f', 'flv',
                                 'rtmp://127.0.0.1:%d/live/%s' % (port, f.stream)], env=f.tool_env,
                                stdout=f.log, stderr=subprocess.STDOUT)
        f.children.append(push)
        until(lambda: part_duration_widths(f.stream), 30, 'the push created no track pages')
        # The recordings start while the writer's pages still have room, so they are attached when it grows them.
        time.sleep(2)
        widths = part_duration_widths(f.stream)
        recordings = {}
        for binary, name in (('MistOutMP4', 'recording.mp4'), ('MistOutEBML', 'recording.mkv')):
            path = f.root / name
            log = (f.root / (name + '.log')).open('wb')
            recorder = subprocess.Popen([str(reader / binary), '-s', f.stream, str(path)], env=f.env, stdout=log,
                                        stderr=subprocess.STDOUT)
            f.children.append(recorder)
            recordings[path] = recorder
        push.wait(timeout=BEFORE + AFTER + 60)
        assert push.returncode == 0, ('the push failed', push.returncode)
        grown = part_duration_widths(f.stream)
        # Let the recordings reach the end of the media, then stop them as a recording of a live stream is stopped.
        time.sleep(5)
        for recorder in recordings.values():
            recorder.send_signal(signal.SIGINT)
            recorder.wait(timeout=20)
        logs = (f.root / 'mist.log').read_text(errors='replace')
        print('%s writes, %s records; part duration widths at the start %s, at the end %s' % (
            writer, reader, widths, grown), flush=True)
        assert 'resizing (reason: not enough parts)' in logs, 'the writer never grew a part table while the recordings ran'
        assert width is None or (set(widths.values()) == {width} and set(grown.values()) == {width}), (
            'the writer\'s track pages do not have %d-byte part durations' % width, widths, grown)
        errors = []
        for path in recordings:
            for selector in ('v:0', 'a:0'):
                original, delivered = packets(source, selector, f.tool_env), packets(path, selector, f.tool_env)
                want, got = outages(original), outages(delivered)
                if len(got) != 1 or abs(got[0] - want[0]) >= 0.15:
                    errors.append('%s %s outages %s differ from the source %s; %d packets from %.3f to %.3f s' % (
                        path.name, selector, got, want, len(delivered), delivered[0] if delivered else -1,
                        delivered[-1] if delivered else -1))
                    continue
                resumed = next(b for a, b in zip(delivered, delivered[1:]) if b - a > 1)
                source_resumed = next(b for a, b in zip(original, original[1:]) if b - a > 1)
                if abs((delivered[-1] - resumed) - (original[-1] - source_resumed)) >= 0.5:
                    errors.append('%s %s holds %.3f s after the outage, the source %.3f s' % (
                        path.name, selector, delivered[-1] - resumed, original[-1] - source_resumed))
        assert not errors, errors
        success = True
        print('PASS %s writes, %s records: every recording keeps the 70 s outage' % (writer, reader), flush=True)
    finally:
        f.close(failed=not success)


if previous == build:
    # The same build on both sides: the control for the directions below.
    run(build, build, None)
else:
    run(previous, build, 2)
    run(build, previous, 3)
