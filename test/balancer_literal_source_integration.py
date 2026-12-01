#!/usr/bin/env python3
"""The source a load balancer returns is used exactly as returned. Variables are only replaced in
sources from the configuration, including the fallback of a balancer.

A real output starts every stream, as it does for a viewer. The input that this ends up in only
records the source that it was given.
"""
import http.server
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time
import urllib.parse
from controller_capacity_lifecycle_integration import Fixture, until

controller, balancer, output = (Path(arg).resolve() for arg in sys.argv[1:4])
f = Fixture(controller, None)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
bin_dir = f.root / 'bin'
bin_dir.mkdir()
for binary in (controller, balancer, output, controller.parent / 'MistUtilNuke'):
    shutil.copy2(binary, bin_dir / binary.name)
# The binaries find the libraries of the build relative to where they are.
for path in controller.parent.iterdir():
    if path.is_dir() and path.name in ('lib', 'subprojects'):
        (bin_dir / path.name).symlink_to(path)
f.controller = str(bin_dir / controller.name)

# Mist only uses inputs of its own version.
version = json.loads(subprocess.check_output([str(bin_dir / balancer.name), '-j'], env=f.env, timeout=20))['version']
capabilities = {'name': 'Probe', 'desc': 'Records its source', 'version': version, 'priority': 9,
                'source_match': 'probe://*'}
started = f.root / 'started'
started.mkdir()
probe = bin_dir / 'MistInProbe'
probe.write_text('''#!%s
import json, os, sys
if '-j' in sys.argv:
    print(json.dumps(%r))
    sys.exit()
stream = sys.argv[sys.argv.index('-s') + 1]
path = os.path.join(%r, stream)
with open(path + '.' + str(os.getpid()), 'w') as out:
    json.dump(sys.argv[-1], out)
os.replace(out.name, path)
''' % (sys.executable, capabilities, str(started)))
probe.chmod(0o755)

# 192.0.2.0/24 is reserved for documentation. Nothing connects to these addresses.
literal = 'probe://192.0.2.1$source/$stream/$wildcard/$year/$made_up?name=$basename'
relay = 'probe://192.0.2.2/relay?token=$stream'
prefix = f.stream
# A balancer may not return a local source, so that leaves the configured fallback.
returned = {prefix + 'literal': literal, prefix + 'relay': relay, prefix + 'fallback': 'probe://127.0.0.1/$stream'}
asked = set()


class Balancer(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        name = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).get('source', [''])[0]
        asked.add(name)
        body = returned.get(name, '').encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Balancer)
threading.Thread(target=server.serve_forever, daemon=True).start()
base = 'balance:http://127.0.0.1:%d/' % server.server_port
fallback = base + '?fallback=' + urllib.parse.quote('probe://192.0.2.3/', safe='') + '$stream'
sources = {prefix + 'literal': base, prefix + 'relay': base, prefix + 'fallback': fallback,
           prefix + 'configured': 'probe://192.0.2.4/$stream/$made_up'}
expected = {prefix + 'literal': literal, prefix + 'relay': relay,
            prefix + 'fallback': 'probe://192.0.2.3/' + prefix + 'fallback',
            prefix + 'configured': 'probe://192.0.2.4/' + prefix + 'configured/replaced'}
f.streams.update(sources)
success = False


def used(name):
    path = started / name
    return json.loads(path.read_text()) if path.exists() else None


try:
    config = f.root / 'config.json'
    config.write_text(json.dumps({
        'config': {'controller': {'interface': '127.0.0.1', 'port': f.api, 'username': None}, 'debug': 4,
                   'protocols': [], 'triggers': {}},
        'variables': {'made_up': {'value': 'replaced'}},
        'streams': {name: {'source': source} for name, source in sources.items()}}))
    f.process = subprocess.Popen([f.controller, '-c', str(config), '-L', str(f.root / 'mist.log')], env=f.env,
                                 stdout=f.log, stderr=subprocess.STDOUT, start_new_session=True)
    f.group = os.getpgid(f.process.pid)
    log = f.root / 'mist.log'
    until(lambda: log.exists() and 'Controller started' in log.read_text(errors='replace'), 30,
          'the controller did not start')
    # The controller publishes the streams and the custom variable after it started.
    time.sleep(3)
    for name in sources:
        f.children.append(subprocess.Popen([str(bin_dir / output.name), '-s', name, str(f.root / (name + '.mkv'))],
                                           env=f.env, cwd=f.root, stdin=subprocess.DEVNULL, stdout=f.log,
                                           stderr=subprocess.STDOUT, start_new_session=True))
    for name in sources:
        until(lambda: used(name), 60, name + ' did not start its input')
    assert asked == {name for name, source in sources.items() if source.startswith('balance:')}, asked
    wrong = {name: (used(name), source) for name, source in expected.items() if used(name) != source}
    assert not wrong, ('started with another source than expected', wrong)
    print('PASS returned sources are used as returned, configured sources have their variables replaced')
    success = True
finally:
    server.shutdown()
    # An output that still waits for its input takes longer to stop than the fixture allows.
    for child in f.children:
        child.terminate()
    for child in f.children:
        child.wait(timeout=90)
    f.close(failed=not success)
