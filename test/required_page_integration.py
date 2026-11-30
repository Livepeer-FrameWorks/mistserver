#!/usr/bin/env python3
"""The controller does not run without a page that other processes need to apply its configuration.

A directory with the name of a trigger page makes creating that page fail. Until the directory is
gone, the controller must keep exiting with an error and being started again by its angel.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
from controller_capacity_lifecycle_integration import Fixture, until

f = Fixture(sys.argv[1], None)
# Not a real trigger. Its name only has to be unique: pages in /dev/shm are shared by the host.
trigger = 'PAGETEST%d' % os.getpid()
name = 'MstTRGR' + trigger
# Without POSIX shared memory pages are files, in a directory of their own below TMP.
pages = Path('/dev/shm') if Path('/dev/shm').is_dir() else Path(f.env['TMP']) / 'mist'
page = pages / name
success = False


def log():
    return ''.join(path.read_text(errors='replace') for path in (f.root / 'mist.log', f.root / 'controller.log')
                   if path.exists())


try:
    pages.mkdir(exist_ok=True)
    page.mkdir()
    config = f.root / 'config.json'
    config.write_text(json.dumps({'config': {
        'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4, 'protocols': [],
        'triggers': {trigger: [{'handler': 'http://127.0.0.1:1/', 'sync': False, 'streams': []}]}}, 'streams': {}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    until(lambda: log().count('Could not create page /%s; restarting the controller' % name) >= 2, 30,
          'the controller did not exit twice without its trigger page')
    assert 'Controller uncleanly shut down! Restarting' in log(), 'the angel did not start the controller again'
    assert 'Controller started' not in log(), 'the controller started without its trigger page'
    page.rmdir()
    until(lambda: 'Controller started' in log(), 30, 'the controller did not start once the page could be created')
    assert page.is_file(), 'the trigger page was not created'
    print('PASS the controller only started once it could create its trigger page')
    success = True
finally:
    if page.is_dir():
        page.rmdir()
    f.close(failed=not success)
