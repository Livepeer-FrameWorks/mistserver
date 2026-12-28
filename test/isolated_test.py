#!/usr/bin/env python3
"""Run a test with its own network, shared memory, processes and temporary folder.

  isolated_test.py COMMAND [ARGUMENT...]
  isolated_test.py --probe

Tests use Mist's default ports, page names made of stream names and PIDs, /tmp/mist_thumbs, and
pkill. In namespaces of its own (Linux only) a test shares none of those with a test that runs at
the same time. The command keeps its user, its working directory and the rest of the file system,
and gets:

- a network with only a loopback interface, which has 127.0.0.0/8, ::1 and 10.255.255.1, and carries
  IPv4 multicast, as WebRTC sessions use between processes. A test that needs the addresses of the
  host sets MIST_TEST_HOST_NETWORK=1 and keeps the network of the host;
- an empty /dev/shm of the usual size, and its own System V and POSIX IPC;
- its own process IDs. Whatever the command leaves running ends with it;
- an empty /tmp and TMPDIR. What its arguments, environment and working directory use below those
  stays visible. With MIST_KEEP_TEST_ARTIFACTS=1 what the command left there is kept.

--probe tells whether all of this works here. Meson only runs tests side by side that need it when
it does. When it did at configuration time and does not at run time, the test ends in an error (99)
instead of sharing anything.
"""
import ctypes
import errno
import fcntl
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import stat
import struct
import sys
import tempfile
import time

ERROR = 99  # Meson reports this exit status as an error of the test, not as a failure.
PREFIX = 'mist-isolated-'

CLONE_NEWNS, CLONE_NEWIPC, CLONE_NEWUSER, CLONE_NEWPID, CLONE_NEWNET = (
    0x00020000, 0x08000000, 0x10000000, 0x20000000, 0x40000000)
MS_NOSUID, MS_NODEV, MS_NOEXEC, MS_BIND, MS_REC, MS_PRIVATE = 2, 4, 8, 4096, 16384, 1 << 18
SIOCADDRT, SIOCGIFFLAGS, SIOCSIFFLAGS, SIOCSIFADDR, SIOCSIFNETMASK = 0x890B, 0x8913, 0x8914, 0x8916, 0x891C
IFF_UP, IFF_MULTICAST, RTF_UP = 1, 0x1000, 1
OWN_ADDRESS = '10.255.255.1'


class Unavailable(Exception):
    pass


def system_call(name, *arguments):
    if getattr(LIBC, name)(*arguments):
        number = ctypes.get_errno()
        raise Unavailable('%s: %s' % (name, os.strerror(number)))


def mount(source, target, kind=None, flags=0, options=None):
    def text(value):
        return None if value is None else os.fsencode(value)
    try:
        system_call('mount', text(source), text(target), text(kind), ctypes.c_ulong(flags), text(options))
    except Unavailable as error:
        raise Unavailable('%s on %s' % (error, target)) from None


def ipv6_loopback():
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as probe:
            probe.bind(('::1', 0))
        return True
    except OSError:
        return False


def enter_namespaces(flags):
    """Leave the namespaces of the host. The process ID namespace starts with the next child."""
    uid, gid = os.getuid(), os.getgid()
    if not os.geteuid() and not LIBC.unshare(flags):
        return
    system_call('unshare', flags | CLONE_NEWUSER)
    # Without a mapping for more users, the group list has to stay as it is.
    for name, text in (('setgroups', 'deny'), ('uid_map', '%d %d 1' % (uid, uid)), ('gid_map', '%d %d 1' % (gid, gid))):
        with open('/proc/self/' + name, 'w') as handle:
            handle.write(text)


def start_loopback(expect_ipv6):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as control:
        request = bytearray(struct.pack('16sH22x', b'lo', 0))
        fcntl.ioctl(control, SIOCGIFFLAGS, request)
        flags = struct.unpack_from('H', request, 16)[0]
        struct.pack_into('H', request, 16, flags | IFF_UP | IFF_MULTICAST)
        fcntl.ioctl(control, SIOCSIFFLAGS, request)

        def address(text):
            return struct.pack('HH4s8x', socket.AF_INET, 0, socket.inet_aton(text))

        # A lookup with AI_ADDRCONFIG finds no IPv4 address, not even 127.0.0.1, on a host whose only one is 127.0.0.1.
        fcntl.ioctl(control, SIOCSIFADDR, struct.pack('16s16s8x', b'lo:1', address(OWN_ADDRESS)))
        fcntl.ioctl(control, SIOCSIFNETMASK, struct.pack('16s16s8x', b'lo:1', address('255.255.255.255')))

        # Joining a multicast group picks the interface from the routes: struct rtentry for 224.0.0.0/4.
        name = ctypes.create_string_buffer(b'lo')
        fcntl.ioctl(control, SIOCADDRT, struct.pack(
            '@L16s16s16sHhLPhPLLH', 0, address('224.0.0.0'), bytes(16), address('240.0.0.0'), RTF_UP, 0, 0, 0, 0,
            ctypes.addressof(name), 0, 0, 0))
    if expect_ipv6 and not ipv6_loopback():
        raise Unavailable('the new network has no IPv6 loopback address')


def temporary_folders():
    """The folders that get a private version, the outer ones first."""
    folders = {'/tmp'}
    for name in ('TMPDIR', 'TMP', 'TEMP'):
        if os.environ.get(name, '').startswith('/'):
            folders.add(os.path.realpath(os.environ[name]))
    return sorted((folder for folder in folders if os.path.isdir(folder)), key=len)


def used_paths(command):
    """The paths that the command names, in any form that lists paths."""
    values = [value for name, value in os.environ.items() if name not in ('TMPDIR', 'TMP', 'TEMP')]
    values += command + [os.getcwd(), os.path.abspath(__file__)]
    paths = set()
    for value in values:
        for piece in [value] + re.split(r'[:=,\s]', value):
            if piece.startswith('/'):
                # A file that the command is to make needs the folder it goes in.
                while not os.path.lexists(piece):
                    piece = os.path.dirname(piece)
                paths.update((os.path.normpath(piece), os.path.realpath(piece)))
    return paths


def hide_temporary_folders(private, command):
    directory, used, folders = os.getcwd(), used_paths(command), temporary_folders()
    # The private folder is itself in a folder that is about to be replaced: reach it through descriptors.
    replacements = []
    for number in range(len(folders)):
        path = os.path.join(private, str(number))
        os.mkdir(path)
        os.chmod(path, 0o1777)
        replacements.append(os.open(path, os.O_RDONLY | os.O_DIRECTORY))
    for folder, descriptor in zip(folders, replacements):
        # A folder inside one that was replaced before is gone from there.
        os.makedirs(folder, exist_ok=True)
        replacement = '/proc/self/fd/%d' % descriptor
        for name in {os.path.relpath(path, folder).split('/')[0] for path in used if path.startswith(folder + '/')}:
            source, target = os.path.join(folder, name), os.path.join(replacement, name)
            if os.path.islink(source):
                os.symlink(os.readlink(source), target)
            elif os.path.lexists(source):
                if os.path.isdir(source):
                    os.mkdir(target)
                else:
                    open(target, 'w').close()
                mount(source, target, flags=MS_BIND | MS_REC)
        mount(replacement, folder, flags=MS_BIND | MS_REC)
        os.close(descriptor)
    # The working directory may be below a folder that was replaced just now.
    os.chdir(directory)


def set_up(private, command, network, expect_ipv6):
    """In the first process of the new process ID namespace."""
    mount(None, '/', flags=MS_REC | MS_PRIVATE)
    mount('proc', '/proc', 'proc', MS_NOSUID | MS_NODEV | MS_NOEXEC)
    size = os.statvfs('/dev/shm')
    mount('tmpfs', '/dev/shm', 'tmpfs', MS_NOSUID | MS_NODEV, 'mode=1777,size=%d' % (size.f_blocks * size.f_frsize))
    hide_temporary_folders(private, command)
    if network:
        start_loopback(expect_ipv6)


def end_as(status):
    """End the way another process did, so that Meson sees the signal that ended the test."""
    if os.WIFSIGNALED(status):
        number = os.WTERMSIG(status)
        if number not in (signal.SIGKILL, signal.SIGSTOP):
            signal.signal(number, signal.SIG_DFL)
        # The process that really ended this way already wrote its core dump.
        import resource
        resource.setrlimit(resource.RLIMIT_CORE, (0, resource.getrlimit(resource.RLIMIT_CORE)[1]))
        os.kill(os.getpid(), number)
    os._exit(os.WEXITSTATUS(status))


def first_process(private, command, network, expect_ipv6, report):
    set_up(private, command, network, expect_ipv6)
    child = os.fork()
    if not child:
        for number in (signal.SIGINT, signal.SIGTERM, signal.SIGPIPE, signal.SIGXFSZ):
            signal.signal(number, signal.SIG_DFL)
        try:
            os.execvp(command[0], command)
        except OSError as error:
            print('cannot run %s: %s' % (command[0], error), file=sys.stderr, flush=True)
            os._exit(127)
    while True:
        # Orphans of the command end up here too.
        pid, status = os.waitpid(-1, 0)
        if pid == child:
            os.write(report, struct.pack('i', status))
            os._exit(0)  # The kernel ends every process that is left in the namespace.


def run(command, network=True):
    """Run the command in its own namespaces and return its wait status."""
    expect_ipv6 = network and ipv6_loopback()
    private = tempfile.mkdtemp(prefix=PREFIX)
    lock = os.open(private, os.O_RDONLY | os.O_DIRECTORY)
    fcntl.flock(lock, fcntl.LOCK_EX)
    remove_abandoned(os.path.dirname(private))
    # Meson signals the whole group: the command handles that itself, and this waits for it.
    for number in (signal.SIGINT, signal.SIGTERM):
        signal.signal(number, signal.SIG_IGN)
    result, report = os.pipe()
    sys.stdout.flush()
    try:
        outer = os.fork()
        if not outer:
            try:
                enter_namespaces(CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWPID | (CLONE_NEWNET if network else 0))
                inner = os.fork()
                if not inner:
                    first_process(private, command, network, expect_ipv6, report)
                os.close(report)
                os.waitpid(inner, 0)
                os._exit(0)
            except (Unavailable, OSError) as error:
                print('cannot isolate this test: %s' % error, file=sys.stderr, flush=True)
            finally:
                os._exit(ERROR)
        os.close(report)
        status = os.read(result, 4)
        os.waitpid(outer, 0)
        return struct.unpack('i', status)[0] if len(status) == 4 else None
    finally:
        if os.environ.get('MIST_KEEP_TEST_ARTIFACTS') == '1' and any(any(Path(path).iterdir()) for path in Path(private).iterdir()):
            kept = private.replace(PREFIX, 'mist-kept-')
            os.rename(private, kept)
            print('kept the temporary files of the test in ' + kept, file=sys.stderr)
        else:
            shutil.rmtree(private, ignore_errors=True)


def remove_abandoned(directory):
    """Remove the folders of runs that were killed before they could do so."""
    for path in Path(directory).glob(PREFIX + '*'):
        try:
            info = path.lstat()
            if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or time.time() - info.st_mtime < 60:
                continue
            handle = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        except OSError:
            continue
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
            shutil.rmtree(path, ignore_errors=True)
        except OSError as error:
            if error.errno not in (errno.EWOULDBLOCK, errno.EACCES):
                raise
        finally:
            os.close(handle)


def main():
    if sys.argv[1:] == ['--probe']:
        if not sys.platform.startswith('linux'):
            print('no namespaces on this system')
            return 1
        status = run(['true'])
        if status != 0:
            return 1
        print('yes')
        return 0
    status = run(sys.argv[1:], network=os.environ.get('MIST_TEST_HOST_NETWORK') != '1')
    if status is None:
        print('Tests were configured to run side by side in namespaces, which does not work here. '
              'Run `meson setup --reconfigure` on this build directory.', file=sys.stderr)
        return ERROR
    sys.stdout.flush()
    end_as(status)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if sys.platform.startswith('linux'):
        LIBC = ctypes.CDLL(None, use_errno=True)
    sys.exit(main())
