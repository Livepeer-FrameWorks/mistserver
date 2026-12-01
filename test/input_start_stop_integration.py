#!/usr/bin/env python3
"""A controller that waits for an input to start still stops when it is told to.

The input of this test never starts its stream and ignores every request to stop, so only the
shutdown of the controller can end that wait.
"""
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until

LIMIT = 15  # The controller waits up to 60 seconds for an input.

controller, any_input = (Path(arg).resolve() for arg in sys.argv[1:3])
f = Fixture(controller, None)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
bin_dir = f.root / 'bin'
bin_dir.mkdir()
for binary in (controller, any_input, controller.parent / 'MistUtilNuke'):
    shutil.copy2(binary, bin_dir / binary.name)
# The binaries find the libraries of the build relative to where they are.
for path in controller.parent.iterdir():
    if path.is_dir() and path.name in ('lib', 'subprojects'):
        (bin_dir / path.name).symlink_to(path)
f.controller = str(bin_dir / controller.name)

# Mist only uses inputs of its own version.
version = json.loads(subprocess.check_output([str(bin_dir / any_input.name), '-j'], env=f.env, timeout=20))['version']
capabilities = {'name': 'Stuck', 'desc': 'Never starts', 'version': version, 'priority': 9, 'source_match': 'stuck://*',
                'always_match': 'stuck://*'}
pids = f.root / 'pids'
pids.mkdir()
stuck = bin_dir / 'MistInStuck'
stuck.write_text('''#!%s
import json, os, signal, sys, time
if '-j' in sys.argv:
    print(json.dumps(%r))
    sys.exit()
for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
    signal.signal(signum, signal.SIG_IGN)
open(os.path.join(%r, str(os.getpid())), 'w').close()
time.sleep(180)
''' % (sys.executable, capabilities, str(pids)))
stuck.chmod(0o755)

log = f.root / 'mist.log'
success = False
try:
    config = f.root / 'config.json'
    config.write_text(json.dumps({
        'config': {'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': []},
        'streams': {f.stream: {'name': f.stream, 'source': 'stuck://source', 'always_on': True, 'debug': 4}}}))
    f.streams.add(f.stream)
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(log)], env=f.env, stdout=f.log,
                                 stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: any(pids.iterdir()), 30, 'the input was not started')
    time.sleep(1)
    started = time.monotonic()
    f.process.send_signal(signal.SIGTERM)
    try:
        f.process.wait(timeout=LIMIT)
    except subprocess.TimeoutExpired:
        raise AssertionError('the controller still runs %d s after it was told to stop' % LIMIT) from None
    print('PASS the controller stopped in %.1f s while it waited for an input' % (time.monotonic() - started), flush=True)
    success = True
finally:
    for path in pids.iterdir():
        with contextlib.suppress(ProcessLookupError):
            os.kill(int(path.name), signal.SIGKILL)
    f.close(failed=not success)
