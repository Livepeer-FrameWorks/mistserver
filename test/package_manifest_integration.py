#!/usr/bin/env python3
"""Every release package lists its files with their SHA-256 hashes in share/mistserver/SHA256SUMS.

The install of this build gets the list from scripts/package-manifest.sh: one line per file or
link, sorted by path, that `sha256sum -c` checks from the install root, without the list itself.
A file changed after the list was written fails that check. The release workflow writes the list
right before it packs each package, also again after signing.
"""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

source, build = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
script = source / 'scripts' / 'package-manifest.sh'
work = Path(tempfile.mkdtemp(prefix='mist-package-manifest-'))
try:
    root = work / 'root'
    subprocess.run(['meson', 'install', '-C', str(build), '--destdir', str(root), '--no-rebuild', '--quiet'],
                   check=True, timeout=600, stdout=subprocess.DEVNULL)
    prefixes = [p for p in root.rglob('bin') if p.is_dir() and any(p.glob('Mist*'))]
    assert prefixes, 'the install has no bin folder with Mist binaries'
    package = prefixes[0].parent
    # A link like the versioned libraries of a package has.
    (package / 'lib').mkdir(exist_ok=True)
    (package / 'lib' / 'libprobe.so.1').write_bytes(b'probe')
    os.symlink('libprobe.so.1', package / 'lib' / 'libprobe.so')
    subprocess.run([str(script), str(package)], check=True, timeout=300)
    manifest = package / 'share' / 'mistserver' / 'SHA256SUMS'
    lines = manifest.read_text().splitlines()
    entries = []
    for line in lines:
        match = re.fullmatch(r'([0-9a-f]{64})  (\S.*)', line)
        assert match, ('a line is not "<sha256>  <path>"', line)
        entries.append((match.group(2), match.group(1)))
    paths = [path for path, _ in entries]
    assert paths == sorted(paths, key=lambda p: p.encode()), 'the list is not sorted by path'
    installed = sorted(str(p.relative_to(package)) for p in package.rglob('*')
                       if (p.is_file() or p.is_symlink()) and p != manifest)
    assert sorted(paths) == installed, ('the list does not name exactly the installed files',
                                        set(installed) ^ set(paths))
    assert 'share/mistserver/SHA256SUMS' not in paths, 'the list names itself'
    assert 'lib/libprobe.so' in paths, 'a link is missing from the list'
    for path, digest in entries:
        assert hashlib.sha256((package / path).read_bytes()).hexdigest() == digest, ('wrong hash', path)
    if shutil.which('sha256sum'):
        subprocess.run(['sha256sum', '--quiet', '-c', str(manifest)], cwd=package, check=True, timeout=300)
        mist = next(p for p in paths if p.startswith('bin/Mist'))
        with (package / mist).open('ab') as changed:
            changed.write(b'\0')
        check = subprocess.run(['sha256sum', '--quiet', '-c', str(manifest)], cwd=package, timeout=300,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        assert check.returncode and mist in check.stdout, ('a changed file passes the check', check.stdout)
    print('PASS the install lists %d files with their SHA-256 hashes' % len(entries), flush=True)

    # Each release package is packed right after its list is written.
    workflow = (source / '.github' / 'workflows' / 'build.yml').read_text().splitlines()
    packs = [i for i, line in enumerate(workflow)
             if re.search(r'tar czf .*mistserver-(linux|darwin)-[a-z0-9]+-(\$\{\{ steps\.version\.outputs\.tag \}\}|\$\{TAG\})'
                          r'\.tar\.gz"? bin/ lib/ share/', line)]
    assert len(packs) >= 4, ('expected the amd64, arm64, darwin and signed darwin packages', packs)
    for i in packs:
        before = [line for line in workflow[max(0, i - 3):i] if line.strip() and not line.strip().startswith('#')]
        assert before and 'scripts/package-manifest.sh' in before[-1], (
            'a package is packed without writing its file list right before', workflow[i].strip())
    print('PASS every release package writes its file list right before it is packed', flush=True)

    # Each image writes the list into the tree it copies into its runtime layer, after the last
    # step that changes a file of that tree.
    for name, tree, last_change in (('Dockerfile.mistserver', '/usr/local', 'ninja install'),
                                    ('Dockerfile.mistserver-onnx', '/mist-runtime/usr/local',
                                     'isolate_native_libraries.sh')):
        steps = re.split(r'\n(?=[A-Z]+ )', (source / name).read_text())
        changed = max(i for i, step in enumerate(steps) if last_change in step)
        listed = [i for i, step in enumerate(steps)
                  if re.search(r'scripts/package-manifest\.sh\s+' + re.escape(tree) + r'\b', step)]
        copied = [i for i, step in enumerate(steps) if step.startswith('COPY --from=mist_build ' + tree + '/')]
        assert listed and copied, (name, 'does not list the files of', tree, listed, copied)
        changes_after = [steps[i].split('\n')[0] for i in range(listed[-1] + 1, copied[0])
                         if re.search(r'\b(install|cp|patchelf|strip|isolate)\b', steps[i]) and tree in steps[i]]
        assert listed[-1] >= changed and not changes_after, (
            name, 'writes its file list before the last change to', tree, changes_after)
    print('PASS every Docker image lists its installed files with their hashes', flush=True)
finally:
    shutil.rmtree(work, ignore_errors=True)
