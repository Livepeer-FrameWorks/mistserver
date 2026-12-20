#!/usr/bin/env python3
"""Commands from the configuration run confined by the sandbox the environment sets.

MIST_CONFIGURED_READ_PATHS, MIST_CONFIGURED_WRITE_PATHS and MIST_CONFIGURED_NET make Mist start a
configured command through MistUtilSandbox, which confines it with Landlock before it runs.
  helper    MistUtilSandbox on its own: reads and writes outside the granted folders, TCP (and UDP
            where the kernel can restrict it) are refused; what is granted works; descriptors the
            caller leaves open do not reach the command; a missing program is reported.
  devices   the device nodes of hardware encoders stay usable: every sandboxed command may open and
            ioctl the basic device nodes and every GPU, capture and accelerator node the machine has,
            and only those. On a machine with a GPU node, a sandboxed program opens it and queries
            its driver.
  mist      a ts-exec source of MistInTS: confined when a sandbox is configured, exactly as before
            when none is; a required sandbox refuses the command when the helper is missing, an
            optional one lets it run with a warning. The confined command gets LD_LIBRARY_PATH
            without the library directories of Mist.
  mptcp     with network off, MPTCP sockets (which Landlock's TCP rules do not see) are refused too.
  io_uring  with network off, io_uring, which can make sockets without the socket call, is refused;
            skipped where io_uring is not available at all.
  abi       MIST_CONFIGURED_SANDBOX_TEST_ABI makes the helper act as if the kernel had an older
            Landlock or none: it refuses without Landlock and where the ABI cannot keep the network
            off, restricts TCP only on ABI 4, and Mist warns or refuses as the policy says.
Linux with Landlock only; elsewhere the test skips.
"""
import ctypes
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

mode, build = sys.argv[1], Path(sys.argv[2]).resolve()
helper = build / 'MistUtilSandbox'


def landlock_abi():
    if not sys.platform.startswith('linux'):
        return 0
    libc = ctypes.CDLL(None, use_errno=True)
    return max(libc.syscall(444, None, ctypes.c_size_t(0), ctypes.c_uint32(1)), 0)


ABI = landlock_abi()
if not ABI:
    # The CI inventory accepts this skip only with this exact reason (check_test_inventory.py).
    print('SKIP: the kernel has no Landlock')
    sys.exit(77)
assert helper.exists(), ('MistUtilSandbox is missing from the build', helper)

work = Path(tempfile.mkdtemp(prefix='mist-sandbox-'))
inside, outside = work / 'inside', work / 'outside'
inside.mkdir()
outside.mkdir()
(inside / 'readable').write_text('inside\n')
(outside / 'secret').write_text('outside\n')
SYSTEM = '/usr:/lib:/lib64:/bin:/etc'
python = shutil.which('python3')


def sandboxed(command, read=None, write=None, net=None, devices=None, pass_fds=(), extra=()):
    env = dict(os.environ)
    for key in ('MIST_CONFIGURED_READ_PATHS', 'MIST_CONFIGURED_WRITE_PATHS', 'MIST_CONFIGURED_NET',
                'MIST_CONFIGURED_DEVICES'):
        env.pop(key, None)
    env['MIST_CONFIGURED_READ_PATHS'] = SYSTEM + ':' + str(inside) + (':' + read if read else '')
    if write:
        env['MIST_CONFIGURED_WRITE_PATHS'] = write
    if net:
        env['MIST_CONFIGURED_NET'] = net
    if devices is not None:
        env['MIST_CONFIGURED_DEVICES'] = devices
    return subprocess.run([str(helper), *extra, '--policy-version', '1', '--', *command], env=env, pass_fds=pass_fds,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)


def ok(result, what):
    assert result.returncode == 0, (what, 'was refused', result.returncode, result.stdout, result.stderr)


def refused(result, what):
    assert result.returncode != 0, (what, 'was allowed', result.stdout)


def helper_mode():
    ok(sandboxed(['cat', str(inside / 'readable')]), 'reading a granted file')
    refused(sandboxed(['cat', str(outside / 'secret')]), 'reading outside the granted folders')
    refused(sandboxed(['sh', '-c', 'echo x > %s' % (outside / 'new')]), 'writing outside the granted folders')
    assert not (outside / 'new').exists()
    ok(sandboxed(['sh', '-c', 'echo x > %s' % (inside / 'new')], write=str(inside)), 'writing in a granted folder')

    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(4)
    port = listener.getsockname()[1]
    connect = [python, '-c', 'import socket; socket.create_connection(("127.0.0.1", %d), 5)' % port]
    refused(sandboxed(connect), 'a TCP connection with network none')
    ok(sandboxed(connect, net='any'), 'a TCP connection with network any')
    listener.close()
    rules = sandboxed(['true'], extra=('--print',)).stdout
    if 'udp restricted' in rules:
        send = [python, '-c', 'import socket; socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b"x", ("127.0.0.1", 9))']
        refused(sandboxed(send), 'a UDP datagram with network none')
        ok(sandboxed(send, net='any'), 'a UDP datagram with network any')
    else:
        print('note: Landlock ABI %d leaves UDP open: %s' % (ABI, rules.strip().splitlines()[-1]))

    # A number no program here opens by itself, so only inheritance can put it in the command.
    opened = os.open(str(inside / 'readable'), os.O_RDONLY)
    leaked = 57
    os.dup2(opened, leaked)
    os.close(opened)
    lister = [python, '-c', 'import os; print(" ".join(os.listdir("/proc/self/fd")))']
    control = subprocess.run(lister, pass_fds=(leaked,), stdout=subprocess.PIPE, text=True, timeout=30)
    assert str(leaked) in control.stdout.split(), ('positive control: the descriptor was not inherited', control.stdout)
    listing = sandboxed(lister, read='/proc', pass_fds=(leaked,))
    os.close(leaked)
    ok(listing, 'listing descriptors')
    assert str(leaked) not in listing.stdout.split(), ('an inherited descriptor reached the command', leaked,
                                                       listing.stdout)
    missing = sandboxed(['no-such-program-in-the-sandbox'])
    assert missing.returncode == 127 and 'cannot execute' in missing.stderr, (missing.returncode, missing.stderr)
    print('PASS the helper confines reads, writes, the network and descriptors (Landlock ABI %d)' % ABI)


def devices_mode():
    rules = sandboxed(['true'], extra=('--print',)).stdout.splitlines()
    devices = {line.split()[1]: int(line.split()[2], 16) for line in rules if line.startswith('device ')}
    for node in ('/dev/null', '/dev/zero', '/dev/urandom'):
        assert node in devices, ('a basic device node is not granted', node, rules)
    ioctl = 1 << 15
    hardware = [p for pattern in ('/dev/dri/*', '/dev/nvidia*', '/dev/nvidia-caps/*', '/dev/video*', '/dev/media*',
                                  '/dev/accel/*', '/dev/dma_heap/*', '/dev/kfd')
                for p in map(str, Path('/').glob(pattern.lstrip('/'))) if Path(p).is_char_device()]
    for node in hardware:
        assert node in devices, ('a hardware device node is not granted', node, rules)
        if ABI >= 5:
            assert devices[node] & ioctl, ('a hardware device node cannot take ioctls', node, hex(devices[node]))
    assert not any(node.startswith('/dev/shm') for node in devices), ('stream memory is granted', rules)
    print('granted device nodes: %s' % ' '.join(sorted(devices)))
    def query(node):
        # DRM_IOCTL_VERSION asks the driver for its name: an ioctl a hardware encoder makes too.
        return [python, '-c', 'import fcntl, os, struct\n'
                'fd = os.open("%s", os.O_RDWR)\n'
                'fcntl.ioctl(fd, 0xC0406400, bytearray(64))\n'
                'print("driver answered")' % node]

    # Only a node this user can query without the sandbox shows what the sandbox takes away: a
    # runner can have a render node that belongs to a group the user is not in.
    usable = [node for node in hardware if node.startswith('/dev/dri/') and
              subprocess.run(query(node), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             timeout=30).returncode == 0]
    gpu = usable[0] if usable else None
    if gpu:
        ok(sandboxed(query(gpu), read='/proc'), 'opening and querying ' + gpu)
        refused(sandboxed(query(gpu), read='/proc', devices='/dev/null'), 'a GPU node left out of MIST_CONFIGURED_DEVICES')
        print('a sandboxed program opened %s and its driver answered' % gpu)
    else:
        print('note: this machine has no GPU node this user may open')
    print('PASS hardware device nodes stay usable in the sandbox, and nothing else of /dev')


def mist_mode():
    from controller_capacity_lifecycle_integration import Fixture
    f = Fixture(build / 'MistController', None)
    f.env['UDP_API'] = 'udp://127.0.0.1:0'
    f.env['MIST_ALLOWED_COMMANDS'] = 'sh'
    success = False
    try:
        def ran(binary, policy, marker, command=None):
            marker.unlink(missing_ok=True)
            env = dict(f.env, **policy)
            log = f.root / 'input.log'
            command = command or 'sh -c "touch %s; sleep 5"' % marker
            child = subprocess.Popen([str(binary), '-s', f.stream, 'ts-exec:' + command],
                                     env=env, cwd=f.root, stdin=subprocess.DEVNULL, stdout=log.open('w'),
                                     stderr=subprocess.STDOUT)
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
            return marker.exists(), log.read_text(errors='replace')

        target = inside / 'marker'
        policy = {'MIST_CONFIGURED_READ_PATHS': SYSTEM}
        assert ran(build / 'MistInTS', {}, target)[0], 'positive control: without a sandbox the command did not run'
        assert not ran(build / 'MistInTS', policy, target)[0], 'a sandboxed command wrote outside its write paths'
        assert ran(build / 'MistInTS', dict(policy, MIST_CONFIGURED_WRITE_PATHS=str(inside)), target)[0], \
            'a sandboxed command could not write in its write path'
        # The sandboxed command gets the loader search path without Mist's library directories, as
        # every other program Mist starts does.
        seen = inside / 'library-path'
        probe = inside / 'probe.sh'
        probe.write_text('printf "%%s" "${LD_LIBRARY_PATH-(unset)}" > %s\nsleep 5\n' % seen)
        library_path = '%s:/srv/vendor/lib:/opt/mist-onnx/lib' % (build.parent / 'lib')
        assert ran(build / 'MistInTS', dict(policy, MIST_CONFIGURED_WRITE_PATHS=str(inside), LD_LIBRARY_PATH=library_path),
                   seen, 'sh %s' % probe)[0], 'the sandboxed probe did not run'
        assert seen.read_text() == '/srv/vendor/lib', ('a sandboxed command received Mist\'s library directories',
                                                       seen.read_text())
        # The same input without MistUtilSandbox next to it.
        lone = work / 'lone'
        lone.mkdir()
        shutil.copy2(build / 'MistInTS', lone / 'MistInTS')
        made, log = ran(lone / 'MistInTS', dict(policy, MIST_CONFIGURED_SANDBOX='required'), target)
        assert not made and 'a sandbox is required' in log, ('a required sandbox let a command run without it', log[-800:])
        made, log = ran(lone / 'MistInTS', policy, target)
        assert made and 'run without their sandbox' in log, ('an optional sandbox did not run the command with a warning',
                                                            log[-800:])
        print('PASS Mist starts configured commands confined, and refuses them only when a sandbox is required')
        success = True
    finally:
        f.close(failed=not success)


def mptcp_mode():
    make = [python, '-c', 'import socket; socket.socket(socket.AF_INET, socket.SOCK_STREAM, 262).close()']
    control = subprocess.run(make, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
    if control.returncode:
        print('note: this kernel makes no MPTCP sockets at all: %s' % control.stderr.strip().splitlines()[-1])
    else:
        refused(sandboxed(make), 'an MPTCP socket with network none')
        ok(sandboxed(make, net='any'), 'an MPTCP socket with network any')
    ok(sandboxed([python, '-c', 'import socket; socket.socket(socket.AF_UNIX).close()']),
       'a local socket with network none')
    print('PASS with network off the sandbox refuses MPTCP sockets as well')


def io_uring_mode():
    # io_uring_setup (system call 425 on every architecture) with an empty parameter block.
    setup = [python, '-c', 'import ctypes, os, sys\n'
             'libc = ctypes.CDLL(None, use_errno=True)\n'
             'fd = libc.syscall(425, 4, ctypes.byref(ctypes.create_string_buffer(120)))\n'
             'if fd < 0:\n'
             '    print("refused:", os.strerror(ctypes.get_errno())); sys.exit(1)\n'
             'os.close(fd); print("io_uring works")']
    control = subprocess.run(setup, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
    if control.returncode:
        # The CI inventory accepts this skip only with this exact reason (check_test_inventory.py).
        print('SKIP: io_uring is not available here (%s)' % control.stdout.strip())
        sys.exit(77)
    refused(sandboxed(setup), 'io_uring with network none')
    ok(sandboxed(setup, net='any'), 'io_uring with network any')
    print('PASS with network off the sandbox refuses io_uring, which can make sockets without the socket call')


def abi_mode():
    def at(abi, command, **kwargs):
        env_before = os.environ.get('MIST_CONFIGURED_SANDBOX_TEST_ABI')
        os.environ['MIST_CONFIGURED_SANDBOX_TEST_ABI'] = str(abi)
        try:
            return sandboxed(command, **kwargs)
        finally:
            if env_before is None:
                os.environ.pop('MIST_CONFIGURED_SANDBOX_TEST_ABI')
            else:
                os.environ['MIST_CONFIGURED_SANDBOX_TEST_ABI'] = env_before

    none = at(0, ['true'])
    assert none.returncode == 126 and 'no Landlock' in none.stderr, ('without Landlock the helper must refuse',
                                                                     none.returncode, none.stderr)
    low = at(3, ['true'])
    assert low.returncode == 126 and 'cannot restrict network' in low.stderr, (
        'ABI 3 cannot keep the network off, so the helper must refuse', low.returncode, low.stderr)
    ok(at(3, ['cat', str(inside / 'readable')], net='any'), 'reading a granted file at ABI 3')
    refused(at(3, ['cat', str(outside / 'secret')], net='any'), 'reading outside at ABI 3')
    tcp = at(4, ['true'], extra=('--print',))
    assert tcp.returncode == 0 and 'udp open' in tcp.stdout, ('ABI 4 restricts TCP only', tcp.stdout, tcp.stderr)
    listener = socket.socket()
    listener.bind(('127.0.0.1', 0))
    listener.listen(4)
    connect = [python, '-c', 'import socket; socket.create_connection(("127.0.0.1", %d), 5)' % listener.getsockname()[1]]
    refused(at(4, connect), 'a TCP connection at ABI 4 with network none')
    listener.close()
    print('PASS the helper refuses without Landlock and where an older ABI cannot keep the network off')

    # Mist itself with no Landlock: an optional sandbox runs the command with a warning, a required
    # one refuses it.
    from controller_capacity_lifecycle_integration import Fixture
    f = Fixture(build / 'MistController', None)
    f.env['MIST_ALLOWED_COMMANDS'] = 'sh'
    success = False
    try:
        marker = inside / 'marker'
        for required in (False, True):
            marker.unlink(missing_ok=True)
            env = dict(f.env, MIST_CONFIGURED_READ_PATHS=SYSTEM, MIST_CONFIGURED_SANDBOX_TEST_ABI='0')
            if required:
                env['MIST_CONFIGURED_SANDBOX'] = 'required'
            log = f.root / 'input.log'
            child = subprocess.Popen([str(build / 'MistInTS'), '-s', f.stream,
                                      'ts-exec:sh -c "touch %s; sleep 5"' % marker], env=env, cwd=f.root,
                                     stdin=subprocess.DEVNULL, stdout=log.open('w'), stderr=subprocess.STDOUT)
            f.children.append(child)
            deadline = time.monotonic() + 4
            while not marker.exists() and child.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            child.terminate()
            child.wait(timeout=10)
            text = log.read_text(errors='replace')
            if required:
                assert not marker.exists() and 'no Landlock' in text, ('a required sandbox ran without Landlock',
                                                                        text[-600:])
            else:
                assert marker.exists() and 'run without their sandbox' in text, (
                    'an optional sandbox must run the command with a warning without Landlock', text[-600:])
        print('PASS without Landlock Mist warns for an optional sandbox and refuses a required one')
        success = True
    finally:
        f.close(failed=not success)


try:
    {'helper': helper_mode, 'devices': devices_mode, 'mist': mist_mode, 'mptcp': mptcp_mode,
     'abi': abi_mode, 'io_uring': io_uring_mode}[mode]()
finally:
    shutil.rmtree(work, ignore_errors=True)
