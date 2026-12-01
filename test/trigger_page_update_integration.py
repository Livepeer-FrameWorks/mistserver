#!/usr/bin/env python3
"""A configured trigger can be found at all times while its page is rewritten.

A probe keeps looking up a trigger. "update" changes its configuration many times, and "restart"
performs rolling restarts of the controller. "leftover" kills the controller and starts another one
with fewer triggers. A trigger that is removed must disappear.
"""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, until

UPDATES = 60
RESTARTS = 3

mode = sys.argv[1]
f = Fixture(sys.argv[2], None)
probe = str(Path(sys.argv[3]).resolve())
trigger = 'PAGETEST%d' % os.getpid()
other = trigger + 'B'
success = False
reader = None


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def triggers(number, *names):
    return {name: [{'handler': 'http://127.0.0.1:1/%d' % number, 'sync': False, 'streams': []}] for name in names}


def is_found(name):
    """Whether a single lookup finds a trigger."""
    result = subprocess.run([probe, name], env=f.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True, timeout=10)
    return 'found' in result.stdout


def start(*names):
    """Starts a controller with these triggers, and waits until it has started."""
    started = log().count('Controller started')
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': [],
        'triggers': triggers(0, *names)}, 'streams': {}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: log().count('Controller started') > started, 30, 'the controller did not start')


def page_path(name):
    folder = Path('/dev/shm') if sys.platform.startswith('linux') else Path(f.env['TMP']) / 'mist'
    return folder / ('MstTRGR' + name)


try:
    # A type that every controller knows, besides the types that only this test uses.
    start(trigger, other, *(['USER_END'] if mode == 'leftover' else []))

    reader = subprocess.Popen([probe, trigger], env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    assert reader.stdout.readline() == 'found\n', 'the trigger was not found'
    if mode == 'update':
        for number in range(1, UPDATES + 1):
            f.request({'config': {'triggers': triggers(number, trigger, other)}})
    elif mode == 'leftover':
        assert is_found(other) and is_found('USER_END'), 'a configured trigger was not found'
        os.killpg(f.group, signal.SIGKILL)
        f.process.wait()
        # A page that this controller did not get to use.
        page_path(other + '.new').write_bytes(page_path(other).read_bytes())
        start(trigger)
    else:
        for number in range(1, RESTARTS + 1):
            os.kill(f.process.pid, signal.SIGUSR1)
            until(lambda: log().count('Controller started') > number, 30, 'the controller did not restart')
    result, _ = reader.communicate(timeout=10)
    print(mode + ': ' + result.strip(), flush=True)
    assert reader.returncode == 0, 'the trigger was missing: ' + result.strip()

    if mode == 'update':
        f.request({'config': {'triggers': triggers(0, trigger)}})
        assert is_found(trigger), 'the remaining trigger was removed'
        until(lambda: not is_found(other), 10, 'a removed trigger is still found')
    if mode == 'leftover':
        left = [name for name in (other, 'USER_END', other + '.new') if page_path(name).exists()]
        assert not left, 'pages of triggers that are not configured: ' + ', '.join(left)
        assert not is_found(other) and not is_found('USER_END'), 'a trigger that is not configured is found'
    print('PASS the trigger was found at all times')
    success = True
finally:
    if reader and reader.poll() is None:
        reader.kill()
        reader.wait()
    f.close(failed=not success)
