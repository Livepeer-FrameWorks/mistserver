#!/usr/bin/env python3
"""The name of a stream cannot add arguments to the command of its source.

A source can be a command that has the part of the stream name after the +, which a viewer chooses."""
import os
from pathlib import Path
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from controller_capacity_lifecycle_integration import Fixture


def main():
    build = Path(sys.argv[1]).resolve()
    f = Fixture(build / 'MistController', None)
    f.env['MIST_ALLOWED_COMMANDS'] = 'touch'
    success = False
    try:
        folder = f.root / 'made'
        folder.mkdir()
        os.chdir(folder)  # Where the command makes a file without a path.
        f.start(streams_override={'cam': {'source': 'ts-exec:touch %s/first-$wildcard' % folder}})

        def made(name):
            for path in folder.iterdir():
                path.unlink()
            try:
                urllib.request.urlopen('http://127.0.0.1:%d/cam+%s.mp4' % (f.http, urllib.parse.quote(name, safe='')), timeout=8).read()
            except (urllib.error.HTTPError, urllib.error.URLError, OSError):
                pass
            time.sleep(1)
            return sorted(path.name for path in folder.iterdir())
        failures = []
        for name, want in (('plain', ['first-plain']), ('a second', []), ('$source', [])):
            got = made(name)
            print('%s cam+%s makes %s' % ('PASS' if got == want else 'FAIL', name, got), flush=True)
            if got != want:
                failures.append((name, got))
        assert not failures, failures
        success = True
    finally:
        os.chdir('/')
        f.close(failed=not success)


if __name__ == '__main__':
    main()
