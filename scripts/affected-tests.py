#!/usr/bin/env python3
"""Build, then run the Meson tests that a change can affect.

  scripts/affected-tests.py [-C BUILD] [--base REF] [--list] [-- MESON TEST ARGUMENTS]

The change is everything since the merge base with REF (default: origin/master, else master):
committed, staged, unstaged and untracked files. What it affects comes from the build:

- A source or header affects every program and library that Ninja's recorded dependencies say was
  built from it, and the tests that run one of those: as their program, in their arguments,
  environment or `depends`.
- A script or fixture affects the tests that use it, directly or through scripts that name or
  import it.
- A test that is given the build root or a program in it can start any program there. The programs
  its scripts name count as used too, and are printed when the test does not declare them. A name
  that a script puts together counts for every program it can lead to.
- A test that can read the source tree itself runs for every change.
- A program that another program names in a string of its sources, and so starts from the folder that
  both are in, counts for every test that uses the other.
- A build file, the wrapper that starts every test, a deleted file, and a file that nothing above
  accounts for affect every test. Each is printed.

A controller asks every connector and process in the build root for its capabilities. That alone
does not make a test depend on a program: the test must name it or declare it.

Media tests skip without MIST_RUN_MEDIA_TESTS=1; this command sets it unless it is set already.
"""
import argparse
import collections
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def output(*command, cwd=None):
    result = subprocess.run(command, cwd=cwd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        sys.exit('%s failed:\n%s%s' % (' '.join(map(str, command)), result.stdout[-4000:], result.stderr))
    return result.stdout


def tool(name):
    path = shutil.which(name)
    if not path:
        sys.exit(name + ' is not installed')
    return path


def build_statements(text):
    """The (outputs, inputs) of every build statement of a Ninja file. Order-only inputs are left
    out: they only have to exist first, and Ninja records which of them a compilation really read."""
    for line in re.sub(r'\$\n *', '', text).splitlines():
        if not line.startswith('build '):
            continue
        tokens = re.findall(r'\|\||[|:]|(?:\$.|[^\s$|:])+', line[len('build '):])
        colon = tokens.index(':')
        inputs = tokens[colon + 2:]
        if '||' in inputs:
            inputs = inputs[:inputs.index('||')]

        def paths(entries):
            return [re.sub(r'\$(.)', r'\1', entry) for entry in entries if entry != '|']
        yield paths(tokens[:colon]), paths(inputs)


class Build:
    def __init__(self, directory):
        self.root = Path(directory).resolve()
        info = self.root / 'meson-info'
        if not (info / 'intro-tests.json').is_file():
            sys.exit('%s is not a Meson build directory; run `meson setup %s` first' % (directory, directory))
        self.source = Path(json.loads((info / 'meson-info.json').read_text())['directories']['source']).resolve()
        self.ninja = tool('ninja')

    def make(self):
        if subprocess.run([self.ninja, '-C', str(self.root)], stdout=sys.stderr).returncode:
            sys.exit('the build failed')

    def load(self):
        def info(name):
            return json.loads((self.root / 'meson-info' / ('intro-%s.json' % name)).read_text())
        self.tests = info('tests')
        self.build_files = {Path(path).resolve() for path in info('buildsystem_files')}
        self.targets = {target['id']: {self.path(name) for name in target['filename']} for target in info('targets')}
        self.users = collections.defaultdict(set)
        for outputs, inputs in build_statements((self.root / 'build.ninja').read_text()):
            for name in inputs:
                self.users[self.path(name)].update(map(self.path, outputs))
        built = None
        for line in output(self.ninja, '-C', str(self.root), '-t', 'deps').splitlines():
            if line and not line[0].isspace():
                built = self.path(line.rsplit(': #deps', 1)[0])
            elif line.strip():
                self.users[self.path(line.strip())].add(built)

    def path(self, name):
        return Path(os.path.normpath(self.root / name))

    def built_from(self, path):
        """Everything that is built from a file, through any number of steps."""
        found, queue = set(), [path]
        while queue:
            for user in self.users.get(queue.pop(), ()):
                if user not in found:
                    found.add(user)
                    queue.append(user)
        return found

    def started_by(self, programs):
        """The programs that each program starts from its own folder: those that its sources name in a string."""
        starts = collections.defaultdict(set)
        by_name = collections.defaultdict(set)
        for program in programs:
            by_name[program.name].add(program)
        for path in list(self.users):
            if path.suffix not in ('.c', '.cpp', '.h', '.hpp') or self.source not in path.parents or not path.is_file():
                continue
            named = by_name.keys() & set(re.findall(r'"(\w+)"', path.read_text(errors='replace')))
            if named:
                for user in self.built_from(path) & programs:
                    starts[user].update(other for name in named for other in by_name[name]
                                        if other != user and other.parent == user.parent)
        return starts


class Scripts:
    """Which files of the source tree a script leads to: the ones it names and the modules it imports."""

    def __init__(self, source):
        self.source = source
        names = output('git', 'ls-files', '-co', '--exclude-standard', '-z', cwd=source).split('\0')
        self.by_name = collections.defaultdict(set)
        for name in filter(None, names):
            path = source / name
            self.by_name[path.name].add(path)
        self.texts = {}

    def text(self, path):
        if path not in self.texts:
            self.texts[path] = path.read_text(errors='replace') if path.is_file() else ''
        return self.texts[path]

    def leads_to(self, path):
        text = self.text(path)
        for word in set(re.findall(r'[\w+-][\w.+-]*\.\w+', text)):
            # Every build file is called meson.build; a changed one affects all tests anyway.
            if word != 'meson.build':
                yield from self.by_name.get(word, ())
        if path.suffix == '.py':
            for line in re.findall(r'^\s*(?:import|from)\s+(.+)$', text, re.M):
                for module in re.findall(r'\w+', line):
                    if (path.parent / (module + '.py')).is_file():
                        yield path.parent / (module + '.py')

    def closure(self, paths):
        found, queue = set(), list(paths)
        while queue:
            path = queue.pop()
            if path in found:
                continue
            found.add(path)
            if path.suffix in ('.py', '.sh'):
                queue.extend(self.leads_to(path))
        return found


# How a script finds the source tree from its own location.
OWN_SOURCE_ROOT = re.compile(r'__file__.*parents\[1\]|__file__.*\.parent\.parent|dirname.*/\.\.')


class Test:
    def __init__(self, row, build, scripts, programs, starts):
        self.name = row['name']
        self.project = row['suite'][0].split(':', 1)[0]
        self.programs = set().union(*(build.targets.get(target, set()) for target in row['depends']))
        used, can_find_programs, self.reads_sources = set(), False, False
        values = [value for value in row['env'].values() if isinstance(value, str)] + row['cmd']
        for value in values:
            for piece in [value] + re.split(r'[:=,]', value):
                # Meson gives the programs it builds relative to the build root, where tests start.
                path = build.path(piece)
                if not piece.startswith('/') and path not in programs:
                    continue
                if path == build.source:
                    self.reads_sources = True
                elif path == build.root:
                    can_find_programs = True
                elif path in programs:
                    self.programs.add(path)
                    can_find_programs = can_find_programs or path.parent == build.root
                elif build.source in path.parents and build.root not in path.parents and path.is_file():
                    used.add(path)
        self.files = scripts.closure(used)
        code = [scripts.text(path) for path in self.files if path.suffix in ('.py', '.sh')]
        self.reads_sources = self.reads_sources or any(map(OWN_SOURCE_ROOT.search, code))
        self.undeclared = set()
        if can_find_programs:
            in_root = {path.name: path for path in programs if path.parent == build.root}
            named = set()
            for text in code:
                named.update(re.findall(r'\bMist\w*', text))
                # A name that is continued with a variable or another string can become any that starts so.
                for start in re.findall(r'\b(Mist(?:In|Out|Proc|Util)?)(?:[\'"] *(?:\+|%)|\{|\$|%s)', text):
                    named.update(name for name in in_root if name.startswith(start))
            self.undeclared = {in_root[name] for name in named & in_root.keys()} - self.programs
        self.started, queue = set(), list(self.programs | self.undeclared)
        while queue:
            new = starts.get(queue.pop(), set()) - self.started
            self.started |= new
            queue.extend(new)


class Selection:
    def __init__(self, build):
        self.build = build
        scripts = Scripts(build.source)
        programs = set().union(*build.targets.values()) if build.targets else set()
        starts = build.started_by(programs)
        self.tests = [Test(row, build, scripts, programs, starts) for row in build.tests]
        # Introspection leaves out the wrapper of the test setups, which starts every test.
        setups = re.findall(r'add_test_setup\((.*?)\)\n', '\n'.join(
            path.read_text(errors='replace') for path in build.build_files if path.name == 'meson.build'), re.S)
        self.wrappers = scripts.closure({path for text in setups for word in re.findall(r"[\w.+-]+\.\w+", text)
                                         for path in scripts.by_name.get(word, ())})

    def affected(self, names):
        """The tests that the changed files affect, the files that affect all, and why each other one matters."""
        everything, selected, reasons = {}, set(), {}
        for name in sorted(names):
            path = Path(os.path.normpath(self.build.source / name))
            if path in self.build.build_files or path.name in ('meson.build', 'meson_options.txt') or path.suffix == '.wrap':
                everything[name] = 'is a build file'
                continue
            if not path.is_file():
                everything[name] = 'was deleted'
                continue
            if path in self.wrappers:
                everything[name] = 'starts every test'
                continue
            built = self.build.built_from(path)
            using = {test for test in self.tests if path in test.files or built & (test.programs | test.undeclared | test.started)}
            if not using and not built:
                everything[name] = 'is not known to the build or to any test'
                continue
            selected |= using
            reasons[name] = len(using)
        if names:
            selected |= {test for test in self.tests if test.reads_sources}
        return (set(self.tests) if everything else selected), everything, reasons


def changed_files(source, base):
    if not base:
        known = [name for name in ('origin/master', 'master')
                 if not subprocess.run(['git', 'rev-parse', '-q', '--verify', name + '^{commit}'], cwd=source,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode]
        if not known:
            sys.exit('there is no origin/master or master to compare with; pass --base')
        base = known[0]
    start = output('git', 'merge-base', base, 'HEAD', cwd=source).strip()
    names = output('git', 'diff', '--name-only', '--no-renames', '-z', start, cwd=source).split('\0')
    names += output('git', 'ls-files', '--others', '--exclude-standard', '-z', cwd=source).split('\0')
    return {name for name in names if name}


def say(*words):
    print(*words, file=sys.stderr)


def report(selection, selected, everything, reasons):
    for name, why in everything.items():
        say('every test: %s %s' % (name, why))
    for name, count in reasons.items():
        say('%5d tests: %s' % (count, name))
    guessed = [test for test in selected if test.undeclared]
    if guessed:
        say('%d of these tests name programs in the build root that they do not declare:' % len(guessed))
        for test in sorted(guessed, key=lambda test: test.name):
            say('  %s: %s' % (test.name, ' '.join(sorted(path.name for path in test.undeclared))))
    readers = sum(test.reads_sources for test in selected)
    say('%d of %d tests are affected; %d of them read the source tree and run for every change' %
        (len(selected), len(selection.tests), readers))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('-C', dest='build', default='build', help='Meson build directory (default: build)')
    parser.add_argument('--base', help='compare with the merge base of this ref')
    parser.add_argument('--files', help='take the changed files from this file (- for stdin) instead of from git')
    parser.add_argument('--list', action='store_true', help='print the names of the tests instead of running them')
    parser.add_argument('meson', nargs='*', help='arguments for `meson test`, after --')
    options = parser.parse_args()

    build = Build(options.build)
    if options.files:
        text = sys.stdin.read() if options.files == '-' else Path(options.files).read_text()
        changed = set(text.split('\n')) - {''}
    else:
        changed = changed_files(build.source, options.base)
    build.make()
    build.load()
    selection = Selection(build)
    selected, everything, reasons = selection.affected(changed)
    report(selection, selected, everything, reasons)
    if options.list:
        for test in selection.tests:
            if test in selected:
                print(test.name)
        return 0
    if not selected:
        return 0
    command = [tool('meson'), 'test', '-C', str(build.root), '--no-rebuild'] + options.meson
    if len(selected) < len(selection.tests):
        # Meson takes these as patterns, and what comes before the first colon as the project.
        command += sorted({'%s:%s' % (test.project, re.sub(r'([*?[])', r'[\1]', test.name)) for test in selected})
    os.environ.setdefault('MIST_RUN_MEDIA_TESTS', '1')
    return subprocess.run(command).returncode


if __name__ == '__main__':
    sys.exit(main())
