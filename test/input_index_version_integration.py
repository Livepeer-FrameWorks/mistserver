#!/usr/bin/env python3
"""The index version an input advertises is the version it writes, and an index it would reject is rebuilt."""
from pathlib import Path
import json
import os
import struct
import subprocess
import sys
import urllib.request

from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]


def unpack(data, at):
    """Decode one packed DTSC value, returning it and the offset after it."""
    kind = data[at]
    if kind == 0x01:
        return struct.unpack('>q', data[at + 1:at + 9])[0], at + 9
    if kind == 0x02:
        size = struct.unpack('>I', data[at + 1:at + 5])[0]
        return data[at + 5:at + 5 + size], at + 5 + size
    if kind in (0xE0, 0xFF, 0x0A):
        members, items, at = {}, [], at + 1
        while data[at:at + 3] != b'\x00\x00\xee':
            if kind == 0x0A:
                item, at = unpack(data, at)
                items.append(item)
                continue
            size = struct.unpack('>H', data[at:at + 2])[0]
            name = data[at + 2:at + 2 + size].decode('latin1')
            members[name], at = unpack(data, at + 2 + size)
        return (items if kind == 0x0A else members), at + 3
    raise AssertionError('unknown packed type 0x%02x' % kind)


def version(index, field):
    header, _ = unpack(index.read_bytes(), 8)
    local = header.get('inputLocalVars', {})
    if isinstance(local, bytes):
        local = json.loads(local or b'{}')
    return local.get(field)


fixture = Fixture(build / 'MistController', ffmpeg)
fixture.env['UDP_API'] = 'udp://127.0.0.1:0'
success = False
try:
    cases, streams = (('EBML', 'mkv'), ('MP4', 'mp4'), ('MP4', 'mov'), ('TS', 'ts')), {}
    for name, extension in cases:
        source = fixture.root / ('source.' + extension)
        subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10:duration=3',
                        '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '10', '-pix_fmt', 'yuv420p', str(source)],
                       env=fixture.tool_env, check=True, timeout=30)
        # Mist discards an index written within 15 s of its source.
        old = source.stat().st_mtime - 60
        os.utime(source, (old, old))
        # One stream per boot: the second must read the stored index, not the first one's shared memory.
        for boot in ('first', 'second'):
            streams[boot + extension + str(os.getpid())] = {'source': str(source)}
    fixture.start(streams_override=streams)
    fixture.streams.update(streams)

    def boot(stream):
        url = 'http://127.0.0.1:%d/json_%s.js' % (fixture.http, stream)
        with urllib.request.urlopen(url, timeout=30) as response:
            response.read()

    for name, extension in cases:
        capabilities = json.loads(subprocess.run([str(build / ('MistIn' + name)), '-j'], env=fixture.env,
                                                 capture_output=True, check=True, timeout=20).stdout)
        rule = capabilities.get('index')
        assert rule and rule.get('field') and rule.get('version'), '%s does not advertise its index version' % name
        index = fixture.root / ('source.' + extension + '.dtsh')

        boot('first' + extension + str(os.getpid()))
        until(index.exists, 20, 'no index was written for .' + extension)
        assert version(index, rule['field']) == rule['version'], (
            '%s advertises %s but wrote %s' % (name, rule, version(index, rule['field'])))

        # Rewrite only the version: the stored index is otherwise intact, so only the version can reject it.
        data = index.read_bytes()
        current = ('"%s":%d' % (rule['field'], rule['version'])).encode()
        # Padded with a space where the older version has fewer digits (10 and 9): still JSON.
        older = str(rule['version'] - 1).rjust(len(str(rule['version'])))
        outdated = ('"%s":%s' % (rule['field'], older)).encode()
        assert len(outdated) == len(current) and data.count(current) == 1, (
            name, extension, 'index does not store its version once', data.count(current))
        index.write_bytes(data.replace(current, outdated))
        assert version(index, rule['field']) == rule['version'] - 1
        boot('second' + extension + str(os.getpid()))
        until(lambda: version(index, rule['field']) == rule['version'], 20,
              '%s kept an outdated .%s index' % (name, extension))
        print('PASS %s .%s writes and requires index %s %d' % (name, extension, rule['field'], rule['version']), flush=True)
    success = True
finally:
    fixture.close(failed=not success)
