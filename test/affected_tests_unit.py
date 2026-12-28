#!/usr/bin/env python3
"""The affected test selection follows the build's own dependencies, and falls back to every test."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

SELECTOR = Path(sys.argv.pop(1)).resolve()

FILES = {
    'meson.build': """project('sample', 'c')
main = shared_library('main', 'lib/main.c', 'lib/extra.c', include_directories: 'lib')
main_dep = declare_dependency(link_with: main, include_directories: 'lib')
copied = custom_target('copied', input: 'lib/copied.h', output: 'copied.h', command: ['cp', '@INPUT@', '@OUTPUT@'])
one = executable('MistOne', 'src/one.c', 'src/shared.c', copied, dependencies: main_dep)
two = executable('MistTwo', 'src/two.c', dependencies: main_dep)
alone = executable('MistAlone', 'src/alone.c')
other = executable('MistOther', 'src/other.c')
subdir('test')
""",
    'lib/main.c': '#include "main.h"\nint main_value(void){return MAIN;}\n',
    'lib/extra.c': 'int extra_value(void){return 2;}\n',
    'lib/main.h': '#define MAIN 1\nint main_value(void);\n',
    'lib/copied.h': '#define COPIED 0\n',
    'src/one.c': '#include "one.h"\n#include "copied.h"\nint shared(void);\n'
                 'int main(void){return main_value() - 1 + shared() + COPIED;}\n',
    'src/one.h': '#include "main.h"\n',
    'src/shared.c': 'int shared(void){return 0;}\n',
    'src/two.c': '#include "main.h"\nint main(void){return main_value() - 1;}\n',
    'src/alone.c': '#include "alone.h"\nconst char *starts = "MistOther";\nint main(void){return ALONE;}\n',
    'src/alone.h': '#define ALONE 0\n',
    'src/other.c': 'int main(void){return 0;}\n',
    'src/unused.c': 'int unused(void){return 0;}\n',
    'test/meson.build': """python = find_program('python3')
sh = find_program('sh')
root = meson.project_build_root()
test('runs one', one)
test('two by argument', python, args: [files('passes.py'), two])
test('alone by depends', python, args: [files('passes.py'), 'nothing'], depends: alone)
test('alone by environment', sh, args: ['-c', 'true'], env: {'PROGRAM': alone.full_path()}, depends: other)
test('odd name [x] *', python, args: [files('imports.py')])
test('finds other through the build root', python, args: [files('finds.py'), root])
test('finds any through the build root', python, args: [files('finds_any.py'), root])
test('shell', sh, args: [files('shell.sh')])
test('reads the source tree', python, args: [files('reads_sources.py')])
test('gets the source root', python, args: [files('passes.py'), meson.project_source_root()])
test('finds any beside the program it gets', python, args: [files('finds_any.py'), other])
add_test_setup('default', exe_wrapper: [sh, meson.current_source_dir() / 'wrapper.sh'], is_default: true)
""",
    'test/wrapper.sh': '#!/bin/sh\nexec "$@"\n',
    'test/passes.py': 'pass\n',
    'test/helper.py': 'import deeper\n',
    'test/deeper.py': 'VALUE = 1\n',
    'test/imports.py': 'from helper import deeper\n',
    'test/finds.py': 'import sys\nprogram = sys.argv[1] + "/MistOther"\n',
    'test/finds_any.py': 'import sys\nfor kind in ("One", "Two"):\n  program = sys.argv[1] + "/Mist" + kind\n',
    'test/shell.sh': '#!/bin/sh\n"$(dirname "$0")/capture.sh"\n',
    'test/capture.sh': '#!/bin/sh\ntrue\n',
    'test/reads_sources.py': 'from pathlib import Path\nROOT = Path(__file__).resolve().parents[1]\n',
    'notes.txt': 'nothing uses this\n',
    '.gitignore': 'build\n__pycache__\n',
}
EVERY = {'runs one', 'two by argument', 'alone by depends', 'alone by environment', 'odd name [x] *',
         'finds other through the build root', 'finds any through the build root', 'shell',
         'reads the source tree', 'gets the source root', 'finds any beside the program it gets'}
# Tests that may read any file of the source tree run for every change.
READERS = {'reads the source tree', 'gets the source root'}
# Tests whose script puts the name of a program in the build root together, so it can be any.
FIND_ANY = {'finds any through the build root', 'finds any beside the program it gets'}
# Tests of the program whose source names the other program, which it starts from its own folder.
STARTS_OTHER = {'alone by depends', 'alone by environment'}


class AffectedTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix='mist-affected-tests-')
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.template = Path(cls.temporary.name).resolve() / 'template'
        for name, text in FILES.items():
            path = cls.template / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        cls.env = {key: value for key, value in os.environ.items() if not key.startswith('GIT_')}
        cls.env.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@example.invalid', GIT_COMMITTER_NAME='t',
                       GIT_COMMITTER_EMAIL='t@example.invalid', GIT_CONFIG_GLOBAL=os.devnull, LC_ALL='C')
        cls.command(cls.template, 'git', 'init', '-q', '-b', 'master')
        cls.command(cls.template, 'git', 'add', '-A')
        cls.command(cls.template, 'git', 'commit', '-qm', 'base')

    @classmethod
    def command(cls, directory, *arguments):
        result = subprocess.run(arguments, cwd=directory, env=cls.env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        assert result.returncode == 0, (arguments, result.stdout)
        return result.stdout

    def setUp(self):
        self.root = Path(self.temporary.name).resolve() / self.id().rsplit('.', 1)[1]
        shutil.copytree(self.template, self.root)
        self.command(self.root, 'meson', 'setup', 'build')

    def write(self, name, text):
        (self.root / name).write_text(text)

    def touch(self, name):
        self.write(name, FILES[name] + '\n')

    def run_selector(self, *arguments):
        return subprocess.run([sys.executable, SELECTOR, '-C', 'build', '--base', 'master', *arguments], cwd=self.root,
                              env=self.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def selected(self, *arguments):
        result = self.run_selector('--list', *arguments)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.report = result.stderr
        return set(result.stdout.splitlines())

    def test_no_change_selects_nothing(self):
        self.assertEqual(self.selected(), set())
        self.assertEqual(self.run_selector().returncode, 0)

    def test_a_source_selects_the_tests_of_its_program(self):
        self.touch('src/shared.c')
        self.assertEqual(self.selected(), READERS | FIND_ANY | {'runs one'})

    def test_a_header_selects_through_other_headers_and_the_library(self):
        self.touch('lib/main.h')
        self.assertEqual(self.selected(), READERS | FIND_ANY | {'runs one', 'two by argument'})

    def test_a_library_source_selects_every_program_that_links_it(self):
        self.touch('lib/extra.c')
        self.assertEqual(self.selected(), READERS | FIND_ANY | {'runs one', 'two by argument'})

    def test_a_generated_header_selects_through_its_input(self):
        self.touch('lib/copied.h')
        self.assertEqual(self.selected(), READERS | FIND_ANY | {'runs one'})

    def test_programs_in_depends_and_the_environment_count(self):
        # The last test starts a program whose name its script puts together, which may be any.
        self.touch('src/alone.h')
        self.assertEqual(self.selected(), READERS | FIND_ANY | {'alone by depends', 'alone by environment'})

    def test_a_program_found_through_the_build_root_counts_and_is_named(self):
        self.touch('src/other.c')
        self.assertEqual(self.selected(), READERS | FIND_ANY | STARTS_OTHER | {'finds other through the build root'})
        self.assertRegex(self.report, r'finds other through the build root.*MistOther')

    def test_a_program_that_another_program_starts_counts(self):
        self.touch('src/other.c')
        self.assertLessEqual(STARTS_OTHER, self.selected())

    def test_a_helper_module_selects_the_scripts_that_import_it(self):
        self.touch('test/deeper.py')
        self.assertEqual(self.selected(), READERS | {'odd name [x] *'})

    def test_a_helper_script_selects_the_scripts_that_run_it(self):
        self.touch('test/capture.sh')
        self.assertEqual(self.selected(), READERS | {'shell'})

    def test_an_unmapped_file_selects_everything_and_is_named(self):
        for name in ('notes.txt', 'src/unused.c'):
            self.touch(name)
            self.assertEqual(self.selected(), EVERY)
            self.assertIn(name, self.report)
            self.write(name, FILES[name])

    def test_a_deleted_file_selects_everything_and_is_named(self):
        (self.root / 'notes.txt').unlink()
        self.assertEqual(self.selected(), EVERY)
        self.assertIn('notes.txt', self.report)

    def test_committed_staged_and_untracked_files_count(self):
        self.command(self.root, 'git', 'switch', '-qc', 'work')
        self.touch('src/other.c')
        self.command(self.root, 'git', 'commit', '-qam', 'change')
        self.touch('test/capture.sh')
        self.command(self.root, 'git', 'add', 'test/capture.sh')
        self.assertEqual(self.selected(), READERS | FIND_ANY | STARTS_OTHER | {'finds other through the build root', 'shell'})
        self.write('new.txt', 'untracked\n')
        self.assertEqual(self.selected(), EVERY)
        self.assertIn('new.txt', self.report)

    def test_a_build_file_selects_everything_and_is_named(self):
        self.touch('test/meson.build')
        self.assertEqual(self.selected(), EVERY)
        self.assertIn('test/meson.build', self.report)

    def test_the_wrapper_of_every_test_selects_everything_and_is_named(self):
        self.touch('test/wrapper.sh')
        self.assertEqual(self.selected(), EVERY)
        self.assertIn('test/wrapper.sh', self.report)

    def test_running_runs_exactly_the_selection(self):
        self.touch('test/deeper.py')
        result = self.run_selector('--', '--num-processes', '2')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r'Ok:\s+3\b')

    def test_a_failing_test_fails_the_command(self):
        self.write('test/imports.py', 'raise SystemExit(1)\n')
        self.assertNotEqual(self.run_selector().returncode, 0)

    def test_an_unknown_base_is_an_error(self):
        self.assertNotEqual(self.run_selector('--list', '--base', 'absent').returncode, 0)


if __name__ == '__main__':
    unittest.main()
