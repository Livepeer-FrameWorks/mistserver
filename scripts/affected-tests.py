#!/usr/bin/env python3
"""Build, then run the Meson tests that a change can affect.

  scripts/affected-tests.py [-C BUILD] [--base REF] [--list] [--times LOG] [-- MESON TEST ARGUMENTS]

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
- A changed build file is judged by what it defines: the base is configured too, with the options of
  this build, and compared. Tests that are new or defined otherwise are affected, and so is what
  uses a program, library or configured file that is built or written otherwise. The version of the
  build, which every commit changes, does not count.
- The wrapper that starts every test, a deleted file, a file that nothing above accounts for, a file
  of a subproject, and build files of a base that cannot be configured affect every test. Each is
  printed.

A controller asks every connector and process in the build root for its capabilities. That alone
does not make a test depend on a program: the test must name it or declare it.

Tests that name the changed files, or are defined otherwise, run first; then all others, also after
a failure. The expected duration comes from earlier runs in any build directory of this user, and
from the logs of `meson test` given with --times.

Media tests skip without MIST_RUN_MEDIA_TESTS=1; this command sets it unless it is set already.
"""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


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


# Prints how each test setup of a build directory starts tests. Introspection leaves this out.
READ_SETUPS = '''
import json, sys
from mesonbuild import build
data = build.load(sys.argv[1])
print(json.dumps([data.test_setup_default_name, sorted(
    (name, [str(getattr(part, 'command', part)) for part in setup.exe_wrapper], sorted(setup.env.get_env({}).items()),
     setup.timeout_multiplier, sorted(setup.exclude_suites)) for name, setup in data.test_setups.items())]))
'''


class Unknown(Exception):
    """What the configuration of a source tree defines cannot be told."""


class Definitions:
    """What configuring a source tree defines, in a form that does not depend on where it is."""

    def __init__(self, tests, statements, files, setups):
        self.tests, self.statements, self.files, self.setups = tests, statements, files, setups

    @classmethod
    def read(cls, root, source, files):
        beside = os.path.relpath(source, root)
        places = [(str(root), '@BUILD@'), (str(source), '@SOURCE@')]
        if root not in source.parents and source not in root.parents:
            places.append((beside, '@SOURCE@'))

        def anywhere(text):
            for place, name in places:
                text = text.replace(place, name)
            # The version comes from `git describe`, so it is another one for every commit.
            return re.sub(r'(PACKAGE_VERSION=)\S+', r'\1', text)

        def digest(text):
            return hashlib.sha256(anywhere(text).encode()).hexdigest()[:16]
        tests = collections.defaultdict(list)
        for row in json.loads((root / 'meson-info' / 'intro-tests.json').read_text()):
            # Meson does not list library folders and targets in the same order every time.
            env = {name: sorted(value.split(os.pathsep)) if name.endswith('_PATH') else value
                   for name, value in row['env'].items()}
            tests[row['name']].append(digest(json.dumps([
                row['cmd'], env, row['workdir'], sorted(row['suite']), row['timeout'], row['is_parallel'],
                row['protocol'], sorted(row['depends'])], sort_keys=True)))
        statements = {}
        text = re.sub(r'\$\n *', '', (root / 'build.ninja').read_text())
        for block in re.findall(r'^(?:build|rule) .*\n(?:[ \t]+.*\n)*', text, re.M):
            if block.startswith('rule '):
                statements[block.split('\n', 1)[0]] = digest(block)
            else:
                for outputs, _ in build_statements(block):
                    for name in outputs:
                        # Statement and rule together say how the output is made.
                        rule = re.search(r'(?<!\$): *(\S+)', block)
                        statements[anywhere(name)] = [digest(block), 'rule ' + rule.group(1) if rule else '']
        contents = {}
        for path in files:
            # A library that is built has links to it, which nothing in the Ninja file makes.
            if path.is_file() and not path.is_symlink():
                contents[str(path.relative_to(root))] = digest(path.read_text(errors='replace'))
        python = 'python3'
        with open(os.path.realpath(tool('meson')), 'rb') as handle:
            first = handle.readline().decode(errors='replace')
        if first.startswith('#!'):
            words = first[2:].split()
            python = words[1] if words[0].endswith('/env') else words[0]
        setups = subprocess.run([python, '-c', READ_SETUPS, str(root)], text=True, capture_output=True)
        if setups.returncode:
            raise Unknown('Meson does not tell how it starts tests: ' + setups.stderr.strip().split('\n')[-1])
        return cls(dict(tests), statements, contents, digest(setups.stdout))

    def made(self, name):
        """How an output is made."""
        block, rule = self.statements[name]
        return block, self.statements.get(rule)

    def changed_since(self, base):
        """The names of the tests and the outputs, as paths in the build root, that the base defines otherwise."""
        if self.setups != base.setups:
            raise Unknown('the setup of every test differs')
        tests = {name for name, ways in self.tests.items() if sorted(ways) != sorted(base.tests.get(name, []))}
        outputs = {name for name in self.statements if not name.startswith('rule ')
                   and (name not in base.statements or self.made(name) != base.made(name))}
        return tests, outputs | {name for name, text in self.files.items() if base.files.get(name) != text}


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

    def definitions(self):
        made = {path for outputs in self.users.values() for path in outputs}
        internal = {'meson-info', 'meson-logs', 'meson-private', 'affected-tests'}
        return Definitions.read(self.root, self.source, [
            path for path in self.users if path not in made and self.root in path.parents
            and path.relative_to(self.root).parts[0] not in internal])

    def definitions_of(self, commit):
        """What this build directory would define for a commit. Configuring it takes a while, so it is kept."""
        def info(name):
            return json.loads((self.root / 'meson-info' / ('intro-%s.json' % name)).read_text())
        options, machine_files, section = [], [], ''
        for line in (self.root / 'meson-private' / 'cmd_line.txt').read_text().splitlines():
            name, _, value = line.partition(' = ')
            if line.startswith('['):
                section = line
            elif section == '[options]' and value:
                options.append('-D%s=%s' % (name, value))
            elif section == '[properties]' and value:
                machine_files += ['--%s-file=%s' % (name.split('_')[0], path) for path in re.findall(r"'([^']+)'", value)]
        # Meson takes these from the environment when a build directory is made, and keeps them.
        for option in info('buildoptions'):
            if option['name'] in ('pkg_config_path', 'cmake_prefix_path') and option['value']:
                options.append('-D%s=%s' % (option['name'], ','.join(option['value'])))
        environment = dict(os.environ)
        for language, compiler in info('compilers').get('host', {}).items():
            variable = {'c': 'CC', 'cpp': 'CXX'}.get(language)
            if variable:
                environment[variable] = ' '.join(compiler['exelist'])
        key = hashlib.sha256(json.dumps([commit, options, machine_files, environment.get('CC'), environment.get('CXX'),
                                         output(tool('meson'), '--version'),
                                         Path(__file__).read_text()]).encode()).hexdigest()[:20]
        kept = self.root / 'affected-tests' / (key + '.json')
        if kept.is_file():
            return Definitions(**json.loads(kept.read_text()))
        with tempfile.TemporaryDirectory(prefix='mist-affected-base-') as temporary:
            place = Path(temporary).resolve()
            source = place / 'source'
            # Through an index of its own, so nothing in the repository changes.
            index = dict(os.environ, GIT_INDEX_FILE=str(place / 'index'))
            for command in (['read-tree', commit], ['checkout-index', '-a', '--prefix=%s/' % source]):
                subprocess.run(['git'] + command, cwd=self.source, env=index, check=True)
            # What the build got for its subprojects is not in the repository.
            if (self.source / 'subprojects').is_dir():
                (source / 'subprojects').mkdir(parents=True, exist_ok=True)
                for path in (self.source / 'subprojects').iterdir():
                    if not os.path.lexists(source / 'subprojects' / path.name):
                        os.symlink(path, source / 'subprojects' / path.name)
            inside = self.source in self.root.parents
            root = source / self.root.relative_to(self.source) if inside else place / 'build'
            say('configuring %s to compare the build files' % commit[:12])
            result = subprocess.run([tool('meson'), 'setup', *options, *machine_files, str(root), str(source)],
                                    env=environment, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode:
                raise Unknown('the base cannot be configured: ' + result.stdout.strip().split('\n')[-1])
            files = [path for path in root.rglob('*') if path.is_file() and path.name not in ('build.ninja', 'compile_commands.json')
                     and not path.relative_to(root).parts[0].startswith('meson-')]
            result = Definitions.read(root, source, files)
        kept.parent.mkdir(exist_ok=True)
        with tempfile.NamedTemporaryFile('w', dir=kept.parent, delete=False) as handle:
            json.dump(vars(result), handle)
        os.replace(handle.name, kept)
        return result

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
        self.name, self.alone = row['name'], not row['is_parallel']
        self.main = build.path(row['cmd'][0])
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
        scripts = self.scripts = Scripts(build.source)
        programs = set().union(*build.targets.values()) if build.targets else set()
        starts = build.started_by(programs)
        self.tests = [Test(row, build, scripts, programs, starts) for row in build.tests]
        # Introspection leaves out the wrapper of the test setups, which starts every test.
        setups = re.findall(r'add_test_setup\((.*?)\)\n', '\n'.join(
            path.read_text(errors='replace') for path in build.build_files if path.name == 'meson.build'), re.S)
        self.wrappers = scripts.closure({path for text in setups for word in re.findall(r"[\w.+-]+\.\w+", text)
                                         for path in scripts.by_name.get(word, ())})

    def affected(self, names, base=None):
        """The tests that the changed files affect, the files that affect all, why each other one
        matters, and the affected tests that name the change."""
        everything, selected, reasons, naming, build_files = {}, set(), {}, set(), []
        for name in sorted(names):
            path = Path(os.path.normpath(self.build.source / name))
            if name.startswith('subprojects/') or path.suffix == '.wrap':
                everything[name] = 'belongs to a subproject'
                continue
            if path in self.build.build_files or path.name in ('meson.build', 'meson_options.txt'):
                build_files.append(name)
                if not self.build.users.get(path):
                    continue
            if not path.is_file():
                everything[name] = 'was deleted'
                continue
            if path in self.wrappers:
                everything[name] = 'starts every test'
                continue
            built = self.build.built_from(path)
            using = self.using(built, path)
            if not using and not built:
                everything[name] = 'is not known to the build or to any test'
                continue
            selected |= using
            naming |= self.naming(path, built) & using
            reasons[name] = len(using)
        if build_files and not everything:
            try:
                if not base:
                    raise Unknown('there is no base to compare with')
                tests, outputs = self.build.definitions().changed_since(self.build.definitions_of(base))
            except Unknown as error:
                everything.update({name: 'is a build file, and ' + str(error) for name in build_files})
            else:
                changed = {self.build.path(name.replace('@BUILD@', str(self.build.root))) for name in outputs}
                defined = {test for test in self.tests if test.name in tests}
                using = defined | self.using(changed.union(*map(self.build.built_from, changed)))
                selected |= using
                naming |= defined
                reasons.update({name: len(using) for name in build_files})
        elif build_files:
            everything.update({name: 'is a build file' for name in build_files})
        if names:
            selected |= {test for test in self.tests if test.reads_sources}
        return (set(self.tests) if everything else selected), everything, reasons, naming

    def using(self, built, path=None):
        return {test for test in self.tests if path in test.files or built & (test.programs | test.undeclared | test.started)}

    def naming(self, path, built):
        """The tests that name a file: in a script or fixture, in the source of their own program, or by
        a program that is made of it. A file in a library is part of all programs, so there only the
        first two count."""
        in_library = any(re.search(r'\.(so|dylib|a|dll)\b', other.name) for other in built)
        word = re.compile(r'\b%s\.(h|hpp|c|cpp|cc)\b' % re.escape(path.stem))
        mains = {test.main for test in self.tests}
        own = set()
        for source in list(self.build.users):
            if source.suffix in ('.c', '.cpp', '.cc') and self.build.source in source.parents and source.is_file() \
                    and (source == path or word.search(source.read_text(errors='replace'))):
                made = self.build.built_from(source)
                if not any(re.search(r'\.(so|dylib|a|dll)\b', other.name) for other in made):
                    own |= made & mains
        return {test for test in self.tests if path in test.files or test.main in own
                or any(word.search(self.scripts.text(file)) for file in test.files if file.suffix in ('.py', '.sh'))
                or not in_library and path.suffix not in ('.h', '.hpp') and built & test.programs}


class Times:
    """How long each test took the last time that it passed, in any build directory of this user."""

    def __init__(self):
        self.path = Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'mistserver' / 'test-times.json'
        self.seconds = {}
        if self.path.is_file():
            self.seconds = json.loads(self.path.read_text())

    def add(self, log):
        """Takes the durations from a JSON log of `meson test`, and returns the tests that failed."""
        failed = []
        for line in Path(log).read_text().splitlines():
            row = json.loads(line)
            # Meson can put the suites and the project before the name, in which it allows no colon.
            name = row['name'].split(':', 1)[-1]
            if row['result'] in ('OK', 'EXPECTEDFAIL'):
                self.seconds[name] = round(row['duration'], 2)
            elif row['result'] != 'SKIP':
                failed.append(name)
        return failed

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile('w', dir=self.path.parent, delete=False) as handle:
            json.dump(self.seconds, handle, indent=0, sort_keys=True)
        os.replace(handle.name, self.path)

    def expected(self, tests, workers):
        """The seconds that these tests take when so many run at a time. One that runs alone waits for the others."""
        free = [0.0] * workers
        for test in tests:
            seconds = self.seconds.get(test.name, 0)
            if test.alone:
                free = [max(free) + seconds] * workers
            else:
                free[free.index(min(free))] += seconds
        return max(free)


def merge_base(source, base):
    if not base:
        known = [name for name in ('origin/master', 'master')
                 if not subprocess.run(['git', 'rev-parse', '-q', '--verify', name + '^{commit}'], cwd=source,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode]
        if not known:
            sys.exit('there is no origin/master or master to compare with; pass --base')
        base = known[0]
    return output('git', 'merge-base', base, 'HEAD', cwd=source).strip()


def changed_files(source, start):
    names = output('git', 'diff', '--name-only', '--no-renames', '-z', start, cwd=source).split('\0')
    names += output('git', 'ls-files', '--others', '--exclude-standard', '-z', cwd=source).split('\0')
    return {name for name in names if name}


def say(*words):
    print(*words, file=sys.stderr)


def duration(seconds):
    return '%.0f min' % (seconds / 60) if seconds >= 120 else '%.0f s' % seconds


def workers(arguments):
    """How many tests Meson runs at a time with these arguments."""
    for number, argument in enumerate(arguments):
        given = re.fullmatch(r'(?:-j|--num-processes)=?(\d*)', argument)
        if given and (given.group(1) or arguments[number + 1:]):
            return max(1, int(given.group(1) or arguments[number + 1]))
    return int(os.environ.get('MESON_TESTTHREADS') or os.cpu_count() or 1)


def report(selection, rounds, everything, reasons, times, at_once):
    for name, why in everything.items():
        say('every test: %s %s' % (name, why))
    for name, count in reasons.items():
        say('%5d tests: %s' % (count, name))
    selected = [test for tests in rounds for test in tests]
    guessed = [test for test in selected if test.undeclared]
    if guessed:
        say('%d of these tests name programs in the build root that they do not declare:' % len(guessed))
        for test in sorted(guessed, key=lambda test: test.name):
            say('  %s: %s' % (test.name, ' '.join(sorted(path.name for path in test.undeclared))))
    readers = sum(test.reads_sources for test in selected)
    say('%d of them read the source tree and run for every change, %d name the change and run first' % (readers, len(rounds[0])))
    line = '%d of %d tests' % (len(selected), len(selection.tests))
    unknown = [test for test in selected if test.name not in times.seconds]
    if len(unknown) < len(selected):
        line += ', about %s with %d at a time (%s one by one)' % (
            duration(sum(times.expected(tests, at_once) for tests in rounds)), at_once,
            duration(sum(times.seconds.get(test.name, 0) for test in selected)))
        line += '; every test takes about %s' % duration(times.expected(selection.tests, at_once))
    if unknown:
        line += '; %d have no known time' % len(unknown)
    say(line)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('-C', dest='build', default='build', help='Meson build directory (default: build)')
    parser.add_argument('--base', help='compare with the merge base of this ref')
    parser.add_argument('--files', help='take the changed files from this file (- for stdin) instead of from git')
    parser.add_argument('--list', action='store_true', help='print the names of the tests instead of running them')
    parser.add_argument('--times', action='append', default=[], metavar='LOG',
                        help='take the duration of each test from this testlog.json of Meson')
    parser.add_argument('meson', nargs='*', help='arguments for `meson test`, after --')
    options = parser.parse_args()

    build = Build(options.build)
    base = merge_base(build.source, options.base)
    if options.files:
        text = sys.stdin.read() if options.files == '-' else Path(options.files).read_text()
        changed = set(text.split('\n')) - {''}
    else:
        changed = changed_files(build.source, base)
    build.make()
    build.load()
    times = Times()
    logs = build.root / 'meson-logs'
    for log in [*sorted(logs.glob('testlog*.json'), key=lambda path: path.stat().st_mtime), *options.times]:
        times.add(log)
    times.save()
    selection = Selection(build)
    selected, everything, reasons, naming = selection.affected(changed, base)
    rounds = [[test for test in selection.tests if test in selected and (test in naming) == first] for first in (True, False)]
    report(selection, rounds, everything, reasons, times, workers(options.meson))
    if options.list:
        for test in rounds[0] + rounds[1]:
            print(test.name)
        return 0
    os.environ.setdefault('MIST_RUN_MEDIA_TESTS', '1')
    status, failed = 0, []
    for number, tests in enumerate(rounds):
        if not tests:
            continue
        log = 'affected-tests-%d' % (number + 1)
        (logs / (log + '.json')).unlink(missing_ok=True)
        # Meson takes the names as patterns, and what comes before the first colon as the project.
        # It runs tests in the order of their definition, so those that go first are a run of their own.
        names = sorted({'%s:%s' % (test.project, re.sub(r'([*?[])', r'[\1]', test.name)) for test in tests})
        status = subprocess.run([tool('meson'), 'test', '-C', str(build.root), '--no-rebuild', '--logbase', log,
                                 *options.meson, *names]).returncode or status
        if (logs / (log + '.json')).is_file():
            failed += times.add(logs / (log + '.json'))
    times.save()
    if failed:
        say('%d failed:' % len(failed))
        for name in failed:
            say('  ' + name)
    return status


if __name__ == '__main__':
    sys.exit(main())
