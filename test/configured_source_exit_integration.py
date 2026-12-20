#!/usr/bin/env python3
"""A ts-exec source that dies shows why, and does not receive Mist's library directories.

The always-on source is a script that records the LD_LIBRARY_PATH it received, writes a line to
its stderr as a program that cannot load would, and exits with status 127. The controller runs it
with LD_LIBRARY_PATH holding the library directories of the Mist install (next to its bin
directory, and /opt/mist-onnx/lib) and a directory of another program. The command must get only
the latter, and the log must name the command, its exit status and its last stderr line.
"""
import json
from pathlib import Path
import sys
from controller_capacity_lifecycle_integration import Fixture, until

build = Path(sys.argv[1]).resolve()
f = Fixture(build / 'MistController', None)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.env['MIST_API_TRUST_LOCAL'] = '1'
prefix = build.parent
foreign = '/srv/vendor/lib'
f.env['LD_LIBRARY_PATH'] = ':'.join([str(prefix / 'lib'), foreign, '/opt/mist-onnx/lib',
                                    str(prefix / 'opt' / 'mist-onnx' / 'lib')])
received = f.root / 'received.txt'
source = f.root / 'dying-source'
source.write_text('#!/bin/sh\nprintf "%%s\\n" "${LD_LIBRARY_PATH-(unset)}" >> %s\n'
                  'echo "dying-source: symbol lookup error: undefined symbol: va_TraceStatus" >&2\nexit 127\n' % received)
source.chmod(0o700)
f.env['MIST_ALLOWED_COMMANDS'] = str(source)
success = False


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


try:
    f.start(streams_override={f.stream: {'source': 'ts-exec:%s' % source, 'always_on': True}})
    until(lambda: received.exists() and 'end of streamed input' in log(), 30, 'the source never ran and ended')
    first = received.read_text().splitlines()[0]
    assert first == foreign, ('the source command received Mist\'s library directories', first)
    print('PASS the source command received only the library directories of other programs', flush=True)
    until(lambda: 'exited with status 127' in log(), 10, 'the exit status of the source command was not logged')
    line = next(l for l in log().splitlines() if 'exited with status 127' in l)
    assert ' FAIL: ' in line, ('the exit of the source command was not logged as a failure', line)
    assert str(source) in line, ('the log line does not name the source command', line)
    assert 'va_TraceStatus' in line, ('the log line does not carry the last stderr line of the command', line)
    print('PASS a source command that exits with status 127 is logged with its last stderr line:', line, flush=True)
    success = True
finally:
    f.close(failed=not success)
