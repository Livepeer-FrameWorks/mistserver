MistServer
==========

[![CI](https://github.com/Livepeer-FrameWorks/mistserver/actions/workflows/ci.yml/badge.svg)](https://github.com/Livepeer-FrameWorks/mistserver/actions/workflows/ci.yml)
[![codecov](https://img.shields.io/codecov/c/github/Livepeer-FrameWorks/mistserver)](https://codecov.io/gh/Livepeer-FrameWorks/mistserver)

MistServer is an open source, public domain, full-featured, next-generation streaming media toolkit for OTT (internet streaming), designed to be ideal for developers and system integrators.

For full documentation, see: https://docs.mistserver.org

For support and assistance, please look on our website at: https://mistserver.org

Getting MistServer onto your system
===================================

We provide pre-compiled binaries for most common operating systems here: https://mistserver.org/download

Using the "Copy install cmd" button will give you a command you can paste into a terminal to set up MistServer running as root under your system's init daemon (systemd recommended, but not required).

You can also manually install, full instructions can be found in our manual: https://docs.mistserver.org/category/installation

Compile instructions
====================

The only supported build system for compiling MistServer is Meson, since CMake support was discontinued in MistServer 3.4.

The project makes full use of Meson's support for "wraps" and all dependencies can be automatically fulfilled through this system. If a system-wide library is available (and compatible), that one will be preferred.

The following command will create a subdirectory named `build` and set it up for compiling MistServer (assuming meson is installed on your system):

```
meson setup build
```

The default options should suffice in most cases, but a full list of possible compile options can be found by running `meson configure`.

Then, to actually build:

```
cd build
ninja
```

That should compile MistServer to your build directory, and it can then be ran by running:

```
./MistController
```

See the "Usage" chapter below for more details on actually running MistServer.
MistServer can be in any directory, as long as all its binaries (that you want/need) are in one directory together.
You can (optionally) install system-wide (usually requires you to be root user or using `sudo`) by running:

```
ninja install
```

Running the tests
=================

`scripts/affected-tests.py` builds, and then runs the tests that a change can affect: everything that differs
from the merge base with `origin/master`, committed or not. It takes the relations from the build itself.

```
scripts/affected-tests.py -C build                  # build and run them
scripts/affected-tests.py -C build --list           # only print their names
scripts/affected-tests.py -C build --base HEAD~3    # compare with another commit
```

It prints how long that takes, judged by earlier runs on this machine (`--times testlog.json` adds those of a
Meson log), and runs the tests that name the changed files first. A failure does not stop the others.

A changed build file is compared with the base: only the tests, programs and flags that it defines otherwise
count. This configures the base once, which takes about 15 seconds. A deleted file, or a file that the build does
not know, selects every test, and the output names it. Most changes in `lib/` select nearly every test too,
because every binary links it. The full suite is:

```
MIST_RUN_MEDIA_TESTS=1 meson test -C build --print-errorlogs
```

On Linux the tests run side by side, each with its own network, shared memory, processes and `/tmp`
(`test/isolated_test.py`). This needs user namespaces, or root with `CAP_SYS_ADMIN`; `meson setup` prints
`Tests run side by side in namespaces: YES` when it works. Elsewhere, such as on macOS, tests that share those
things run one at a time. On Ubuntu 24.04 `sysctl -w kernel.apparmor_restrict_unprivileged_userns=0` allows user
namespaces, and a Docker container needs `--privileged`. Run `meson setup --reconfigure build` after changing that.

Package file list
=================

Every release package (`mistserver-<platform>-<tag>.tar.gz`) carries `share/mistserver/SHA256SUMS`: the
installed files and links of the package, one per line as `<sha256 in lowercase hex><two spaces><path>`.
Paths are relative to the install root (the folder that holds `bin/`, `lib/` and `share/`), sorted by
their bytes, and a link is listed with the hash of the file it points to. The list leaves out itself.
`scripts/package-manifest.sh <install-root>` writes it; the release workflow runs it right before it packs
each package, and again after signing on macOS. To check an installed package:

```
cd <install-root> && sha256sum -c share/mistserver/SHA256SUMS
```

Usage
=====

MistServer is booted by starting the `MistController` binary, which then scans the directory it is stored in for further `Mist*` binaries and runs them to discover what inputs/outputs/processes are available. (Yes, this means you can delete any binary you don't want/need and it will just do what you expect/want.)

Running the controller in a terminal will walk you through a brief first-time setup, and then listen on port 4242 for API connections.
Accessing port 4242 from a web browser will bring up a web interface capable of easily running most API commands for human-friendly configuration.
If there is no interactive terminal when MistServer is first started, the first-time setup can be completed using the web interface instead.

Full usage instructions and API specifications can be found in the online manual: https://docs.mistserver.org/

Contributing
============

If you're interested in contributing to MistServer development, please reach out to us through info@mistserver.org. Full contribution guidelines will be made available soon.

