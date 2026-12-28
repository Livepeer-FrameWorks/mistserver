#!/usr/bin/env python3
"""Tests in their own namespaces share no ports, shared memory, processes or temporary files."""
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

WRAPPER = str(Path(sys.argv.pop(1)).resolve())

# Takes one of everything that a Mist test uses under a fixed name, waits until its partner has done
# so too, and looks for traces of the partner. The first argument is a folder that both can see.
SHARER = r'''
import os, socket, struct, sys, time
from pathlib import Path
meeting, name = Path(sys.argv[1]), sys.argv[2]
sockets = []
for family, address in ((socket.AF_INET, '0.0.0.0'), (socket.AF_INET, '127.0.0.1'), (socket.AF_INET6, '::1')):
    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
        if address == '127.0.0.1' and kind == socket.SOCK_STREAM: continue
        holder = socket.socket(family, kind)
        holder.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 0)
        holder.bind((address, 4242 if address != '127.0.0.1' else 4243))
        sockets.append(holder)
with open('/dev/shm/MstIsolationProbe', 'x') as page: page.write(name)
assert os.listdir('/dev/shm') == ['MstIsolationProbe'], os.listdir('/dev/shm')
os.makedirs('/tmp/mist_thumbs')
Path('/tmp/mist_thumbs/probe').write_text(name)
os.environ.get('TMPDIR') and Path(os.environ['TMPDIR'], 'probe').write_text(name)
(meeting / name).write_text(str(os.getpid()))
deadline = time.monotonic() + 20
while len(list(meeting.iterdir())) < 2:
    assert time.monotonic() < deadline, 'the partner did not start'
    time.sleep(.01)
assert Path('/dev/shm/MstIsolationProbe').read_text() == name
assert Path('/tmp/mist_thumbs/probe').read_text() == name
own = [entry for entry in Path('/proc').iterdir() if entry.name.isdigit()]
commands = [(entry / 'cmdline').read_bytes() for entry in own]
partner = {'one': 'two', 'two': 'one'}[name]
assert not any(command.endswith(b'\0' + partner.encode() + b'\0') for command in commands), commands
(meeting / (name + '-done')).write_text('')
while not (meeting / (partner + '-done')).exists():
    assert time.monotonic() < deadline, 'the partner failed'
    time.sleep(.01)
'''


class IsolatedTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='mist-isolation-unit-')
        self.addCleanup(temporary.cleanup)
        self.folder = Path(temporary.name).resolve()

    def start(self, *command, **options):
        return subprocess.Popen([sys.executable, WRAPPER, *map(str, command)], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, start_new_session=True, **options)

    def output(self, *command, status=0, **options):
        process = self.start(*command, **options)
        text = process.communicate(timeout=30)[0]
        self.assertEqual(process.returncode, status, text)
        return text

    def python(self, code, *arguments, **options):
        return self.output(sys.executable, '-c', code, *arguments, **options)

    def test_two_at_once_share_nothing(self):
        for temporary in ({}, {'TMPDIR': str(self.folder / 'elsewhere')}):
            with self.subTest(temporary):
                (self.folder / 'elsewhere').mkdir(exist_ok=True)
                meeting = self.folder / ('meeting%d' % len(temporary))
                meeting.mkdir()
                pair = [self.start(sys.executable, '-c', SHARER, meeting, name, env=dict(os.environ, **temporary))
                        for name in ('one', 'two')]
                for process in pair:
                    text = process.communicate(timeout=40)[0]
                    self.assertEqual(process.returncode, 0, text)

    def test_multicast_reaches_a_process_of_the_same_test(self):
        self.python("""
import socket, struct
receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
receiver.bind(('224.0.0.224', 0))
receiver.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton('224.0.0.224') + bytes(4))
receiver.settimeout(5)
sender = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sender.sendto(b'stun', receiver.getsockname())
assert receiver.recv(16) == b'stun'
""")

    def test_ipv4_names_resolve_as_on_a_host_with_a_network(self):
        self.python("""
import socket
for host in ('127.0.0.1', '224.0.0.224'):
    assert socket.getaddrinfo(host, 5000, socket.AF_UNSPEC, socket.SOCK_DGRAM, 0, socket.AI_ADDRCONFIG)
""")

    def test_the_user_folder_and_environment_stay(self):
        text = self.python('import os; print(os.getuid(), os.getgid(), os.getcwd(), os.environ["KEPT"])',
                           cwd=self.folder, env=dict(os.environ, KEPT='yes'))
        self.assertEqual(text.split(), [str(os.getuid()), str(os.getgid()), str(self.folder), 'yes'])

    def test_paths_the_command_names_stay_visible_and_writable(self):
        # The temporary folder of this test holds what a build in /tmp would.
        with tempfile.TemporaryDirectory(prefix='mist-isolation-build-', dir='/tmp') as build:
            (Path(build) / 'input').write_text('built')
            self.python('import sys; from pathlib import Path; b = Path(sys.argv[1]); '
                        'assert (b / "input").read_text() == "built"; (b / "output").write_text("made")', build)
            self.assertEqual((Path(build) / 'output').read_text(), 'made')

    def test_nothing_is_left_behind(self):
        with tempfile.TemporaryDirectory(prefix='mist-isolation-left-', dir='/tmp') as parent:
            self.python('from pathlib import Path; import tempfile; '
                        'Path("/tmp/mist-isolation-stray").write_text("x"); tempfile.mkdtemp()',
                        env=dict(os.environ, TMPDIR=parent))
            self.assertEqual(os.listdir(parent), [])
        self.assertFalse(Path('/tmp/mist-isolation-stray').exists())

    def test_what_the_command_leaves_running_ends_with_it(self):
        marker = self.folder / 'alive'
        self.python('import subprocess, sys; subprocess.Popen([sys.executable, "-c", '
                    '"import sys, time\\nwhile True: open(sys.argv[1], \'a\').write(\'x\'); time.sleep(.05)", '
                    'sys.argv[1]], start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); '
                    'import time; time.sleep(.5)', marker)
        size = marker.stat().st_size
        self.assertGreater(size, 0)
        time.sleep(.5)
        self.assertEqual(marker.stat().st_size, size)

    def test_exit_status_and_signal_pass_through(self):
        self.output('sh', '-c', 'exit 77', status=77)
        self.output('sh', '-c', 'kill -ABRT $$', status=-signal.SIGABRT)
        self.output('sh', '-c', 'kill -KILL $$', status=-signal.SIGKILL)
        self.output('/absent/program', status=127)

    def test_the_command_starts_with_default_signals(self):
        self.python('import signal; assert signal.getsignal(signal.SIGTERM) == signal.SIG_DFL; '
                    'ignored = int(next(l for l in open("/proc/self/status") if l.startswith("SigIgn")).split()[1], 16); '
                    'assert not ignored & (1 << (signal.SIGTERM - 1) | 1 << (signal.SIGINT - 1)), hex(ignored)')

    def test_a_timeout_ends_the_command(self):
        marker = self.folder / 'ready'
        process = self.start(sys.executable, '-c', 'import sys, time; open(sys.argv[1], "w").close(); time.sleep(60)',
                             marker)
        deadline = time.monotonic() + 20
        while not marker.exists() and time.monotonic() < deadline:
            time.sleep(.01)
        os.killpg(process.pid, signal.SIGTERM)
        process.communicate(timeout=10)
        self.assertEqual(process.returncode, -signal.SIGTERM)

    def test_the_network_of_the_host_stays_on_request(self):
        def network(**environment):
            return self.python('import os; print(os.readlink("/proc/self/ns/net"))', env=dict(os.environ, **environment))
        host = os.readlink('/proc/self/ns/net')
        self.assertEqual(network(MIST_TEST_HOST_NETWORK='1').strip(), host)
        self.assertNotEqual(network(MIST_TEST_HOST_NETWORK='').strip(), host)


if __name__ == '__main__':
    probe = subprocess.run([sys.executable, WRAPPER, '--probe'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if probe.returncode:
        print('SKIP: ' + probe.stdout.strip())
        sys.exit(77)
    unittest.main()
