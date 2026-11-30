#!/usr/bin/env python3
"""Keep publishing URLs and push targets, which carry stream keys, out of the logs."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r"\b(?:[A-Z]+_MSG|logExitReason|onFail)\s*\((.*?)\);", re.S)


class PushRefusalLogs(unittest.TestCase):
    def test_every_output_omits_publishing_urls_on_refusal(self):
        leaks = []
        for path in sorted((ROOT / "src/output").glob("*.cpp")):
            source = path.read_text()
            for match in CALL.finditer(source):
                call = match.group(1)
                if (re.search(r"push.*(?:reject|refus|not allowed)", call, re.I | re.S)
                        and re.search(r"\b(?:reqUrl|qUrl)\b", call)):
                    line = source.count("\n", 0, match.start()) + 1
                    leaks.append(f"{path.name}:{line}: {call.strip()}")
        self.assertEqual(leaks, [], "Publishing credentials in refusal logs:\n" + "\n".join(leaks))

    def test_no_log_line_carries_a_push_target(self):
        # A push target's path and arguments hold the destination's stream key. HTTP::logTarget keeps
        # the part that is safe to log. Recordings to files and targets of other kinds are not listed.
        target = re.compile(
            r"""getString\("target"\)|\bstreamOut\b|\bpushUrl\.(?:path|args|getUrl|getBareUrl)\b"""
            r"""|\btarget\.getUrl\(\)|\b(?:target|newTarget|stream_target|originalTarget)\.c_str\(\)"""
            r"""|\btgt\.substr\(|\bapp\.c_str\(\)""")
        files = [*sorted((ROOT / "src/output").glob("output*.cpp")), ROOT / "lib/stream.cpp",
                 ROOT / "src/controller/controller_push.cpp"]
        # Segment files a recording writes, and NDI or SDP destinations, hold no stream key.
        harmless = ("Switching to next push target filename", "Failed to open file, aborting",
                    "Requested NDI source", "Target segmented output", "Removing .SDP file")
        leaks = []
        for path in files:
            source = path.read_text()
            for match in CALL.finditer(source):
                call = match.group(1)
                if target.search(re.sub(r"HTTP::logTarget\((?:[^()]|\([^()]*\))*\)", "", call)) \
                        and not any(text in call for text in harmless):
                    line = source.count("\n", 0, match.start()) + 1
                    leaks.append(f"{path.name}:{line}: {' '.join(call.split())[:110]}")
        self.assertEqual(leaks, [], "Push targets in logs:\n" + "\n".join(leaks))


if __name__ == "__main__":
    unittest.main()
