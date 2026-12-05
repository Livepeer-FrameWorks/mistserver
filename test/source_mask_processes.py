#!/usr/bin/env python3
"""Every process that offers source_mask applies it through src/process/source_mask.h.

There an unset, null or empty source_mask keeps the source track as it is, true hides it from
viewers, pushes and restreams, and a number keeps only the consumers it names. A process that
reads the option on its own can read "" as mask 0 or true as mask 1.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
# The values a source_mask option offers, as the help text describes them.
OFFERED = {'""': 'Keep original value', '255': 'Everything', '4': 'Processing tasks (not viewers, not pushes)',
           '6': 'Processing and pushing tasks (not viewers)', '5': 'Processing and viewer tasks (not pushes)'}


class SourceMaskProcesses(unittest.TestCase):
    def sources(self):
        return sorted([*ROOT.glob("src/**/*.cpp"), *ROOT.glob("src/**/*.h")])

    def test_offered_options_are_applied_through_the_helper(self):
        missing = []
        for path in sorted(ROOT.glob("src/process/*.cpp")):
            source = path.read_text()
            if '["source_mask"]["name"]' in source and "maskSourceTracks(" not in source:
                missing.append(path.name)
        self.assertEqual(missing, [], "Processes that offer source_mask but do not apply it through maskSourceTracks")

    def test_nothing_reads_the_value_on_its_own(self):
        own = re.compile(r"""\["source_mask"\]\s*\.\s*as\w+\(|validateTrack\([^;]*source_mask""")
        readers = []
        for path in self.sources():
            if path.name == "source_mask.h":
                continue
            source = path.read_text(errors="replace")
            for match in own.finditer(source):
                readers.append(f"{path.relative_to(ROOT)}:{source.count(chr(10), 0, match.start()) + 1}")
        self.assertEqual(readers, [], "source_mask read without the helper")

    def test_capabilities_describe_what_the_helper_does(self):
        helps, wrong = set(), []
        for path in sorted(ROOT.glob("src/process/*.cpp")):
            source = path.read_text()
            helps.update(re.findall(r'\["source_mask"\]\["help"\]\s*=\s*("[^"]*")', source))
            values = re.findall(r'\["source_mask"\]\["select"\]\[(\d+)u\]\[0u\]\s*=\s*([^;]+);', source)
            names = dict(re.findall(r'\["source_mask"\]\["select"\]\[(\d+)u\]\[1u\]\s*=\s*"([^"]*)";', source))
            for index, value in values:
                if OFFERED.get(value.strip()) != names.get(index):
                    wrong.append(f"{path.name}: {value.strip()} is offered as {names.get(index)!r}")
        self.assertEqual(wrong, [], "source_mask values with another description")
        self.assertEqual(len(helps), 1, ("every process describes source_mask the same way", helps))


if __name__ == "__main__":
    unittest.main()
