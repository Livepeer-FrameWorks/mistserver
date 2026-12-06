#!/usr/bin/env python3
"""A stand-alone process logs through a MistUtilLog child that reads its stderr. That child prints
every line the process writes up to its exit, and the process is never killed by writing to it."""
import os
import subprocess
import sys

env = dict(os.environ)
env.pop("MIST_CONTROL", None)
for binary in sys.argv[1:]:
    for attempt in range(3):
        result = subprocess.run([binary, "--debug", "10", "-j"], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, timeout=30, env=env)
        assert result.returncode >= 0, (binary, "killed by signal", -result.returncode, result.stderr[-2000:])
        assert result.stdout.lstrip().startswith("{"), (binary, "printed no capabilities")
        assert "Grim reaper stop" in result.stderr, (binary, "the log child lost the lines written at exit",
                                                      result.stderr[-2000:])
print("PASS stand-alone processes log up to their exit and are not killed by their log child")
