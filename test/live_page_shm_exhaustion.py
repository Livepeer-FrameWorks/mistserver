#!/usr/bin/env python3
"""Live writers that run out of shared memory refuse frames, and keep their index right.

Every case runs on its own small tmpfs mounted over /dev/shm in a private mount namespace, so it uses
the real memory allocation without taking memory from any other test. Making that mount needs root,
passwordless sudo or unprivileged user namespaces. This test fails without any of them: it must never
pass, or be skipped, without having run out of memory. In a container, add the SYS_ADMIN capability and
allow mounting (--cap-add SYS_ADMIN --security-opt apparmor=unconfined).
"""
import os
from pathlib import Path
import subprocess
import sys

SIZE = 160  # MiB
CASES = ('exhaust', 'refusedkey', 'nopage')


def inside(uid, gid, binary):
    """In the namespace: mount a fresh tmpfs for every case and run it as the calling user."""
    def drop():
        if os.geteuid() == 0 and uid:
            os.setgroups([])
            os.setgid(gid)
            os.setuid(uid)

    failed = False
    for case in CASES:
        subprocess.run(['mount', '-t', 'tmpfs', '-o', 'size=%dm,mode=1777' % SIZE, 'tmpfs', '/dev/shm'], check=True)
        stat = os.statvfs('/dev/shm')
        assert stat.f_blocks * stat.f_frsize == SIZE << 20, 'the private /dev/shm does not have the expected size'
        result = subprocess.run([binary, case], preexec_fn=drop, timeout=60, capture_output=True, text=True)
        print('%s %s' % ('PASS' if not result.returncode else 'FAILED', case), flush=True)
        if result.returncode:
            print('exit status %d\n%s' % (result.returncode, result.stderr[-2000:]), flush=True)
            failed = True
        subprocess.run(['umount', '/dev/shm'], check=True)
    return failed


def main():
    if sys.argv[1] == '--inside':
        sys.exit(inside(int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]))
    binary = str(Path(sys.argv[1]).resolve())
    namespace = ['unshare', '--mount', '--propagation', 'private']
    probe = ['mount', '-t', 'tmpfs', '-o', 'size=1m', 'tmpfs', '/dev/shm']
    ways = [namespace] if os.geteuid() == 0 else [['sudo', '-n'] + namespace,
                                                  ['unshare', '--user', '--map-root-user'] + namespace[1:]]
    errors = []
    for way in ways:
        try:
            tried = subprocess.run(way + probe, capture_output=True, text=True, timeout=20)
        except (FileNotFoundError, subprocess.TimeoutExpired) as error:
            errors.append('%s: %s' % (' '.join(way), error))
            continue
        if tried.returncode:
            errors.append('%s: %s' % (' '.join(way), tried.stderr.strip()))
            continue
        # A user namespace only maps the calling user, as root: there is no other user to run as.
        mapped = '--user' in way
        uid, gid = (0, 0) if mapped else (os.getuid(), os.getgid())
        keep = ['env'] + ['%s=%s' % (key, os.environ[key]) for key in
                          ('PATH', 'LD_LIBRARY_PATH', 'ASAN_OPTIONS', 'GCOV_PREFIX', 'GCOV_PREFIX_STRIP') if key in os.environ]
        sys.exit(subprocess.run(way + keep + [sys.executable, str(Path(__file__).resolve()), '--inside', str(uid), str(gid),
                                              binary]).returncode)
    print('FAILED: cannot mount a private /dev/shm, so nothing was tested\n' + '\n'.join(errors), file=sys.stderr)
    sys.exit(1)


if __name__ == '__main__':
    main()
