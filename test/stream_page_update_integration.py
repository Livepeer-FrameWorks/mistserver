#!/usr/bin/env python3
"""A stream's configuration can be read at all times while its page is rewritten.

A probe keeps reading the page. "update" changes the configuration many times, "restart" performs
rolling restarts, and "leftover" kills the controller and starts another one with fewer streams.
The other modes make it impossible to write a changed page for a while. Nothing changes the
configuration after that, so the controller has to try again by itself. "retry" blocks the page
itself, "blocked" the new page, and "withdrawn" the new page for so long that the outdated one is
removed.
"""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
from controller_capacity_lifecycle_integration import Fixture, until

UPDATES = 60
RESTARTS = 3

mode = sys.argv[1]
f = Fixture(sys.argv[2], None)
probe = str(Path(sys.argv[3]).resolve())
stream = 'pagetest%d' % os.getpid()
# The names of these start with the name of the stream, so a cleanup must not mix them up.
other, third = stream + 'b', stream + 'b.new'
success = False
reader = None
values = []


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def entry(name, number):
    return {'name': name, 'source': 'push://', 'probe': number}


def page_path(name, prefix='MstSCnf'):
    folder = Path('/dev/shm') if sys.platform.startswith('linux') else Path(f.env['TMP']) / 'mist'
    return folder / (prefix + name)


def block(path):
    """Puts a directory where a page has to be written."""
    path.unlink(missing_ok=True)
    path.mkdir()
    (path / 'in-the-way').write_text('')


def unblock(path):
    (path / 'in-the-way').unlink()
    path.rmdir()


def start(*names):
    """Starts a controller with these streams, and waits until it has started."""
    started = log().count('Controller started')
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': []},
        'streams': {name: entry(name, 0) for name in names}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: log().count('Controller started') > started, 30, 'the controller did not start')


def change(number):
    f.request({'addstream': {stream: entry(stream, number)}})


def read_values():
    for line in reader.stdout:
        values.append(line.strip())


try:
    start(stream, other, third)
    reader = subprocess.Popen([probe, stream], env=f.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    thread = threading.Thread(target=read_values)
    thread.start()
    until(lambda: 'value 0' in values, 10, 'the configuration was not found')

    if mode == 'update':
        for number in range(1, UPDATES + 1):
            change(number)
            until(lambda: 'value %d' % number in values, 10, 'change %d was not noticed' % number)
    elif mode == 'restart':
        for number in range(1, RESTARTS + 1):
            os.kill(f.process.pid, signal.SIGUSR1)
            until(lambda: log().count('Controller started') > number, 30, 'the controller did not restart')
    elif mode != 'leftover':
        blocked = page_path(stream) if mode == 'retry' else page_path(stream, 'MstNCnf')
        block(blocked)
        try:
            change(1)
            time.sleep(3)
            assert 'value 1' not in values, 'the blocked change was applied'
            assert mode == 'retry' or page_path(stream).exists(), 'the previous page was removed at once'
            if mode == 'withdrawn':
                outdated = page_path(stream).read_bytes()
                until(lambda: not page_path(stream).exists(), 20, 'the outdated page stays in use')
                # Removing a page can fail, which leaves it there like this.
                page_path(stream).write_bytes(outdated)
                until(lambda: not page_path(stream).exists(), 10, 'the outdated page is not removed again')
        finally:
            unblock(blocked)
        until(lambda: 'value 1' in values, 10, 'the change was not tried again')
    else:
        assert page_path(other).exists() and page_path(third).exists(), 'a stream has no page'
        os.killpg(f.group, signal.SIGKILL)
        f.process.wait()
        unused = page_path(stream + 'x', 'MstNCnf')
        unused.write_bytes(page_path(other).read_bytes())
        start(stream, third)
        left = [path.name for path in (page_path(other), unused) if path.exists()]
        assert not left, 'pages of streams that are not configured: ' + ', '.join(left)
        assert page_path(third).exists(), 'the page of a configured stream was removed'

    reader.stdin.close()
    thread.join(10)
    reader.wait(timeout=10)
    print('%s: %s' % (mode, values[-1]), flush=True)
    # These modes hide the page on purpose.
    assert reader.returncode == 0 or mode in ('retry', 'withdrawn'), values[-1]

    if mode == 'update':
        f.request({'deletestream': [stream]})
        until(lambda: not page_path(stream).exists(), 10, 'a removed stream still has its page')
        assert page_path(other).exists() and page_path(third).exists(), 'another stream lost its page'
    print('PASS the configuration could be read at all times')
    success = True
finally:
    if reader and reader.poll() is None:
        reader.kill()
        reader.wait()
    f.close(failed=not success)
