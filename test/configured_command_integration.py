#!/usr/bin/env python3
"""Commands in the configuration only run if MIST_ALLOWED_COMMANDS lists their program.

Every case runs a command that creates a file, so that file shows whether the command ran.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until
from test_ports import free_port

build = Path(sys.argv[1]).resolve()
f = Fixture(build / 'MistController', None)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.env['MIST_API_TRUST_LOCAL'] = '1'
f.env.pop('MIST_ALLOWED_COMMANDS', None)
success = False


def log():
    path = f.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def runs(binary, option, allowed, command='touch', target=None, env=None):
    """Runs one Mist binary with a command in its source or target. Returns whether that ran."""
    marker = f.root / 'marker'
    marker.unlink(missing_ok=True)
    env = dict(env or f.env)
    if allowed is not None:
        env['MIST_ALLOWED_COMMANDS'] = allowed
    target = target or '%s%s %s' % (option, command, marker)
    child = subprocess.Popen([str(build / binary), '-s', f.stream, target], env=env,
                             cwd=f.root, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    f.children.append(child)
    deadline = time.monotonic() + 4
    while not marker.exists() and child.poll() is None and time.monotonic() < deadline:
        time.sleep(0.05)
    time.sleep(0.2)
    child.terminate()
    try:
        child.wait(timeout=5)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait()
    return marker.exists()


def start(name, allowed):
    """Starts a controller whose trigger handler and custom variable both create a file."""
    handler = f.root / (name + '-handler')
    trigger, variable = f.root / (name + '-trigger'), f.root / (name + '-variable')
    handler.write_text('#!/bin/sh\ntouch %s\necho true\n' % trigger)
    handler.chmod(0o700)
    config = f.root / (name + '.json')
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': [],
        'triggers': {'SYSTEM_START': [{'handler': str(handler), 'sync': True, 'streams': [], 'default': 'true'}]}},
        'variables': {'made_up': {'target': 'touch %s' % variable, 'interval': 1, 'waitTime': 1}}, 'streams': {}}))
    env = dict(f.env)
    if allowed is not None:
        env['MIST_ALLOWED_COMMANDS'] = allowed.replace('HANDLER', str(handler))
    (f.root / 'mist.log').unlink(missing_ok=True)
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: 'Controller started' in log(), 30, 'the controller did not start')
    return trigger, variable


def stop():
    f.process.terminate()
    f.process.wait(timeout=20)


try:
    # MistInH264 only runs its command once a stream takes its media, so it has no case here.
    for binary, option in (('MistInTS', 'ts-exec:'), ('MistInEBML', 'mkv-exec:'),
                           ('MistOutEBML', 'mkv-exec:'), ('MistOutHTTPTS', 'ts-exec:')):
        assert runs(binary, option, '*'), (binary, 'positive control: the command did not run')
        assert runs(binary, option, 'ffmpeg,touch'), (binary, 'a listed command did not run')
        for allowed, command in ((None, 'touch'), ('', 'touch'), ('ffmpeg', 'touch'), ('touch2', 'touch'),
                                 ('touch', '/usr/bin/touch'), ('touch', '/bin/sh -c touch'), ('touch', './touch')):
            assert not runs(binary, option, allowed, command), (binary, allowed, command, 'ran')

    # MistOutHTTPTS sends an SRT target, and MistInTS reads an SRT source, through srt-live-transmit,
    # a command each builds itself, so that runs whatever is allowed. Configuring that same command as
    # a target or source still needs it listed.
    helpers = f.root / 'helpers'
    helpers.mkdir()
    helper = helpers / 'srt-live-transmit'
    helper.write_text('#!/bin/sh\ntouch %s\nexec cat >/dev/null\n' % (f.root / 'marker'))
    helper.chmod(0o700)
    with_helper = dict(f.env, PATH='%s:%s' % (helpers, f.env.get('PATH', '')))
    srt = 'srt://127.0.0.1:%d?streamid=made-up' % free_port()
    for binary, configured in (('MistOutHTTPTS', 'ts-exec:srt-live-transmit file://con ' + srt),
                               ('MistInTS', 'ts-exec:srt-live-transmit %s file://con' % srt)):
        for allowed in (None, '', 'ffmpeg'):
            assert runs(binary, '', allowed, target=srt, env=with_helper), (binary, allowed, 'the SRT helper did not run')
            assert not runs(binary, '', allowed, target=configured, env=with_helper), \
                (binary, allowed, 'a configured srt-live-transmit ran')
        assert runs(binary, '', 'srt-live-transmit', target=configured, env=with_helper), \
            (binary, 'a listed srt-live-transmit did not run')

    for name, allowed, expected in (('none', None, False), ('all', 'HANDLER,touch', True)):
        created = start(name, allowed)
        if expected:
            for path in created:
                until(path.exists, 15, '%s: a listed command did not run' % path.name)
        else:
            until(lambda: log().count('MIST_ALLOWED_COMMANDS does not list') >= 2, 15, 'the refusals are not logged')
            time.sleep(2)
            assert not any(path.exists() for path in created), 'a command that is not listed ran'
            # The API can change what is configured, but not what may run.
            extra = f.root / 'extra'
            f.request({'config': {'env': {'MIST_ALLOWED_COMMANDS': '*'}, 'MIST_ALLOWED_COMMANDS': '*'},
                       'MIST_ALLOWED_COMMANDS': '*',
                       'variable_add': {'second': {'target': 'touch %s' % extra, 'interval': 1, 'waitTime': 1}}})
            time.sleep(3)
            assert not extra.exists(), 'a command added through the API ran'
        stop()
    print('PASS only listed commands ran')
    success = True
finally:
    f.close(failed=not success)
