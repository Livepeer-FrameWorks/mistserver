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
        # the part that is safe to log. Every source file is checked: the names below are push
        # targets wherever they are logged, and so is what a file hands to Util::externalWriter.
        target = re.compile(
            r"""getString\("target"\)|\bstreamOut\b|\bpushUrl\.(?:path|args|getUrl|getBareUrl)\b"""
            r"""|\btarget\.getUrl\(\)|\b(?:target|newTarget|tmpTarget|origTarget|stream_target|originalTarget|segment)\.c_str\(\)"""
            r"""|\btgt\.substr\(|\bapp\.c_str\(\)|\bargv\[[1-9]\]""")
        writer = re.compile(r"\b(?:externalWriter|finishExternalWriter)\s*\(\s*(?:const\s+std::string\s*&\s*)?(\w+)\s*,")
        files = sorted([*ROOT.glob("lib/*.cpp"), *ROOT.glob("lib/*.h"), *ROOT.glob("src/**/*.cpp"), *ROOT.glob("src/**/*.h")])
        # NDI destinations and sources, a token's address and a custom variable's command hold no
        # stream key.
        harmless = ("Requested NDI source", "NDI: ", "Failed to set NDI source", "JWT mismatch on IP",
                    "Updating custom variable")
        leaks = []
        for path in files:
            source = path.read_text(errors="replace")
            written = set(writer.findall(source))
            local = re.compile(r"(?<![.>\w])(?:%s)\b(?!\s*\()" % "|".join(sorted(written))) if written else None
            for match in CALL.finditer(source):
                call = match.group(1)
                shown = re.sub(r"HTTP::logTarget\((?:[^()]|\([^()]*\))*\)", "", call)
                if (target.search(shown) or (local and local.search(shown))) and not any(text in call for text in harmless):
                    line = source.count("\n", 0, match.start()) + 1
                    leaks.append(f"{path.relative_to(ROOT)}:{line}: {' '.join(call.split())[:110]}")
        self.assertEqual(leaks, [], "Push targets in logs:\n" + "\n".join(leaks))

    def test_processes_and_librist_log_no_push_destination(self):
        # Processes push too: Livepeer uploads to a gateway URL that names its stream, and libRIST
        # is handed a target with its secrets. Only HTTP::logTarget of them is logged.
        destination = re.compile(r"""\btarget\.getUrl\(\)|\bristURL\b|\btarget\.c_str\(\)""")
        files = [*sorted((ROOT / "src/process").glob("*.cpp")), *sorted((ROOT / "src/process").glob("*.h")),
                 ROOT / "src/output/output_tsrist.cpp"]
        leaks = []
        for path in files:
            source = path.read_text()
            for match in CALL.finditer(source):
                call = match.group(1)
                if destination.search(re.sub(r"HTTP::logTarget\((?:[^()]|\([^()]*\))*\)", "", call)):
                    line = source.count("\n", 0, match.start()) + 1
                    leaks.append(f"{path.name}:{line}: {' '.join(call.split())[:110]}")
        self.assertEqual(leaks, [], "Push destinations in process logs:\n" + "\n".join(leaks))


if __name__ == "__main__":
    unittest.main()
