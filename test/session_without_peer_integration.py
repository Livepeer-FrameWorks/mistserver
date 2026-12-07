#!/usr/bin/env python3
"""The session of an input without a peer address looks up no host name.

An input that reads a pipe, such as a ts-exec source, has no peer address. Its session used to
get the host "unknown" and look that name up. Where the resolver does not answer, as on a runner
whose DNS server times out, the session retried for five seconds before it started, and a
processing stream ran that long without its consumers. Here every name lookup fails as unavailable
and is logged; the session must start without one.
"""
import os
from pathlib import Path
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until

build, ffmpeg, preload = Path(sys.argv[1]).resolve(), sys.argv[2], str(Path(sys.argv[3]).resolve())
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
lookups = f.root / 'lookups.txt'
f.env['LD_PRELOAD'] = preload
f.env['MIST_TEST_RESOLVER_LOG'] = str(lookups)
f.env['MIST_ALLOWED_COMMANDS'] = ffmpeg
f.streams.add(f.stream)
success = False


def log():
    paths = (f.root / 'mist.log', f.root / 'input.log')
    return ''.join(path.read_text(errors='replace') for path in paths if path.exists())


try:
    source = f.root / 'source.ts'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=10', '-t', '20',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '10', str(source)], check=True, env=f.tool_env,
                   timeout=60)
    url = 'ts-exec:%s -v error -nostdin -re -i %s -c copy -f mpegts pipe:1' % (ffmpeg, source)
    f.start(streams_override={f.stream: {'source': url}})
    started = time.monotonic()
    with (f.root / 'input.log').open('wb') as input_log:
        f.children.append(subprocess.Popen([str(build / 'MistInTS'), '-s', f.stream, url], env=f.env,
                                           stdout=input_log, stderr=subprocess.STDOUT))
    until(lambda: 'Started new session I' in log(), 20, 'the session of the input never started')
    took = time.monotonic() - started
    names = lookups.read_text().split() if lookups.exists() else []
    retries = [line for line in log().splitlines() if 'Temporary failure resolving' in line]
    print('the input session started %.1fs after the input; name lookups: %s' % (took, names), flush=True)
    assert 'unknown' not in names, ('the session of an input without a peer looked up the name "unknown"', names)
    assert not retries, ('a session waited for a resolver', retries[:2])
    print('PASS the session of an input without a peer looks up no host name', flush=True)
    success = True
finally:
    f.close(failed=not success)
