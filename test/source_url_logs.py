#!/usr/bin/env python3
"""Keep source URLs, which carry credentials and capability tokens, out of the logs.

A source, and what it leads to (playlists, segments, keys, redirects, camera stream URIs), can hold
a password, a token or a stream key in its credentials, path or arguments. HTTP::logTarget keeps
the part that is safe to log. Every input, every library file and the camera discovery of the
controller are checked; the names below hold such a URL wherever they are logged.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
# Every log macro, those named after a purpose (such as RETRIEVE_FAIL_MSG) included.
CALL = re.compile(r"\b(?:[A-Z_]+_MSG|logExitReason|onFail)\s*\((.*?)\);", re.S)
# What is safe to log: what logTarget keeps, and the status code that a parsed response holds in url.
SAFE = re.compile(r"(?:HTTP::)?logTarget\((?:[^()]|\((?:[^()]|\([^()]*\))*\))*\)|\bresponse\.url\.c_str\(\)")
# The names hold a source URL as a variable and as a member (caps.mediaXAddr, it->second.url), and
# a URL's path and arguments hold its tokens.
SOURCE = re.compile(
    r"""getString\("input"\)|\bget(?:Bare|Proxy)?Url\(\)|Content-Base|\bstream_cfg\.toString\(\)"""
    r"""|\bcmd(?:line)?\.str\(\)|(?:\.|->)uri\.c_str\(\)"""
    r"""|(?<!\w)(?:inCfg|inpt|input|uri|url|uriSrc|relurl|urlBuffer|newUrl|lastRequestedSetup|location"""
    r"""|serviceUrl|snapshotUri|xaddrs|mediaXAddr|webControlUrl|srcPath|playlistFile|playlistLocation|tmpFn"""
    r"""|streamid|source|currentSource)\.c_str\(\)|\burl\.(?:path|args)\.c_str\(\)""")
# Names that hold a source URL in one file and something else elsewhere.
LOCAL = {
    "input_hls.cpp": re.compile(r"(?<![.>\w])(?:line|filename)\.c_str\(\)|\bntry\.filename\b"),
}


def files():
    return sorted([*ROOT.glob("lib/*.cpp"), *ROOT.glob("lib/*.h"), *ROOT.glob("src/input/*.cpp"),
                   *ROOT.glob("src/input/*.h"), *ROOT.glob("src/controller/controller_discovery*.cpp")])


class SourceUrlLogs(unittest.TestCase):
    def test_no_log_line_carries_a_source_url(self):
        leaks = []
        for path in files():
            source = path.read_text(errors="replace")
            local = LOCAL.get(path.name)
            for match in CALL.finditer(source):
                shown = SAFE.sub("", match.group(1))
                if SOURCE.search(shown) or (local and local.search(shown)):
                    line = source.count("\n", 0, match.start()) + 1
                    leaks.append(f"{path.relative_to(ROOT)}:{line}: {' '.join(match.group(1).split())[:110]}")
        self.assertEqual(leaks, [], "Source URLs in logs:\n" + "\n".join(leaks))


if __name__ == "__main__":
    unittest.main()
