#!/usr/bin/env python3
"""The parameters of an SRT viewer cannot make its output write, read or remove files.

A recording can be cut into segments with a playlist, which its target names in parameters. An SRT
viewer sends parameters as well, in its stream id. Here one names a playlist on this host that lists
another file, which a recording would remove before it starts over."""
from pathlib import Path
import socket
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture
from test_ports import free_port


def main():
    build, ffmpeg = Path(sys.argv[1]).resolve(), sys.argv[2]
    f = Fixture(build / 'MistController', ffmpeg)
    success = False
    try:
        port = free_port()
        f.start(media='mp4', extra_protocols=[{'connector': 'TSSRT', 'interface': '127.0.0.1', 'port': port}])
        time.sleep(3)
        folder = f.root / 'files'
        folder.mkdir()
        playlist, listed = folder / 'list.m3u8', folder / 'listed.ts'
        text = '#EXTM3U\n#EXTINF:1,\nlisted.ts\n'

        def view(params):
            """Plays with these parameters and returns how many bytes arrive."""
            playlist.write_text(text)
            listed.write_text('keep')
            out = f.root / 'received.ts'
            out.unlink(missing_ok=True)
            url = 'srt://127.0.0.1:%d?mode=caller&streamid=%s' % (port, f.stream + params)
            subprocess.run([ffmpeg, '-v', 'error', '-y', '-t', '6', '-i', url, '-c', 'copy', '-f', 'mpegts', str(out)],
                           env=f.tool_env, stdin=subprocess.DEVNULL, timeout=60)
            time.sleep(1)
            return out.stat().st_size if out.exists() else 0
        failures = []

        def expect(name, ok, detail=''):
            print('%s %s %s' % ('PASS' if ok else 'FAIL', name, '' if ok else detail), flush=True)
            if not ok:
                failures.append(name)
        size = view('')
        expect('a viewer without parameters receives the stream', size > 10000, size)
        for name, params in (('a playlist', '%3Fm3u8%3Dfile://{0}/list.m3u8%26segment%3Dfile://{0}/new$segmentCounter.ts'),
                             ('segments', '%3Fsplit%3D1%26nxt-split%3D1%26segment%3Dfile://{0}/new$segmentCounter.ts')):
            size = view(params.format(folder))
            expect(name + ' in the stream id removes no file', listed.exists())
            expect(name + ' in the stream id changes no file', playlist.read_text() == text, playlist.read_text()[:80])
            new = sorted(p.name for p in folder.iterdir() if p not in (playlist, listed))
            expect(name + ' in the stream id writes no file', not new, new[:4])
            expect(name + ' in the stream id still plays the stream', size > 10000, size)
            for p in folder.iterdir():
                p.unlink()
        web = socket.create_server(('127.0.0.1', 0))
        web.setblocking(False)
        view('%%3Fappend%%3D1%%26segment%%3Dx$segmentCounter%%26m3u8%%3Dhttp://127.0.0.1:%d/list.m3u8' % web.getsockname()[1])
        try:
            web.accept()[0].close()
            fetched = True
        except BlockingIOError:
            fetched = False
        web.close()
        expect('an address in the stream id is not fetched', not fetched)
        assert not failures, failures
        success = True
    finally:
        f.close(failed=not success)


if __name__ == '__main__':
    main()
