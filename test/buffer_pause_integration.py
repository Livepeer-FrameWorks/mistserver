#!/usr/bin/env python3
"""Time in which a live buffer did not run is not inactivity, but an idle buffer still stops.

"active" stops the processes of a running processing recording for longer than the inactivity
timeout, as a host that stalls does. The recording must hold every frame of the source.

"idle" stops the source for good, and lets the buffer run only briefly between stops. No data
arrives any more, so the buffer must still end, within a bounded time.

"frozen" stops only the recording, until its session ends because it got no updates. The session
also ends the recording, which is then incomplete: it must fail and leave no file.

"signal" and "stop-sessions" end the recording on purpose. It must end cleanly and keep its file.
"""
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, process_table, processes, until

TIMEOUT = 30  # INPUT_TIMEOUT
PAUSE = TIMEOUT + 10
STALL, RUN = 6, 1  # How long the buffer stops and runs in each cycle of "idle".
IDLE_LIMIT = 2 * TIMEOUT + 2 * STALL + 10
FREEZE_LIMIT = 45  # A session ends 15 seconds after the last update, and then stops its connections.
RATE = 24

mode = sys.argv[1]
SECONDS = 20 if mode == 'active' else 90  # Only "active" plays its source to the end.
build, ffmpeg, ffprobe = Path(sys.argv[2]).resolve(), sys.argv[3], sys.argv[4]
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.streams.add(f.stream)  # Teardown stops its buffer, which would wait for a new source.
success = False
stopped = set()


def media(*names):
    """The processes of this stream that run one of these binaries. The stream name is unique, but a
    session only has its own name on its command line, which the process that started it logged."""
    result = set()
    sessions = set(re.findall(r'Booting new session (\w+)', ''.join(
        path.read_text(errors='replace') for path in (f.root / 'input.log', f.root / 'output.log') if path.exists())))
    for pid, (_, _, state, command) in process_table().items():
        if not command:
            try:
                command = Path('/proc/%d/cmdline' % pid).read_bytes().replace(b'\0', b' ').decode(errors='replace')
            except OSError:
                continue
        for name in names:
            ours = not sessions.isdisjoint(command.split()) if name == 'MistSession' else f.stream in command
            if ours and not state.startswith('Z') and str(build / name) in command:
                result.add(pid)
    return result


def send(pids, signum):
    for pid in pids:
        try:
            os.kill(pid, signum)
        except ProcessLookupError:
            stopped.discard(pid)
            continue
        (stopped.add if signum == signal.SIGSTOP else stopped.discard)(pid)


def packets(path):
    return json.loads(subprocess.check_output(
        [ffprobe, '-v', 'error', '-select_streams', 'v:0', '-show_packets', '-show_data_hash', 'md5', '-of', 'json',
         str(path)], env=f.tool_env, timeout=60))['packets']


try:
    source = f.root / 'source.mp4'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=%d' % RATE,
                    '-t', str(SECONDS), '-c:v', 'libx264', '-preset', 'ultrafast', '-bf', '0', '-g', str(RATE),
                    '-pix_fmt', 'yuv420p', '-movflags', '+faststart', str(source)],
                   check=True, env=f.tool_env, timeout=60)
    f.start(streams_override={f.stream: {'source': str(source), 'process_controlled_realtime': True,
                                         'realtime_speed': 1, 'processes': []}})
    with (f.root / 'input.log').open('wb') as log:
        f.children.append(subprocess.Popen([str(build / 'MistInMP4'), '-g', '4', '-r', '-s', f.stream, str(source)],
                                           cwd=f.root, env=f.env, stdout=log, stderr=subprocess.STDOUT))
    input_log = lambda: (f.root / 'input.log').read_text(errors='replace')
    until(lambda: 'VoD metadata has' in input_log(), 15, 'the realtime input never initialized its buffer')
    recording = f.root / 'recording.mkv'
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', f.stream,
                                   str(recording) + '?video=all&audio=none&subtitle=none&meta=none'],
                                  env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(output)
    until(lambda: recording.exists() and recording.stat().st_size, 15, 'the recording never started')
    time.sleep(3)
    assert output.poll() is None, 'the recording ended before the test stopped anything'
    buffers = media('MistInBuffer')
    assert buffers, 'the stream has no buffer'

    if mode == 'active':
        for name in ('MistInMP4', 'MistOutEBML', 'MistSession'):
            assert media(name), name + ' was not found'
        # A host that stalls stops all of them. A session that runs while its recording does not
        # ends that recording on purpose.
        paused = media('MistInMP4', 'MistInBuffer', 'MistOutEBML', 'MistSession') | processes(f.group)
        send(paused, signal.SIGSTOP)
        time.sleep(PAUSE)
        send(paused, signal.SIGCONT)
        status = output.wait(timeout=SECONDS + 30)
        assert 'no activity for' not in input_log(), 'the buffer counted the time it did not run as inactivity'
        assert status == 0, ('the recording failed', status)
        wanted, got = ([p['data_hash'] for p in packets(path)] for path in (source, recording))
        assert got == wanted, ('frames differ', len(wanted), len(got))
        print('PASS the recording kept all %d frames across a stop of %ds' % (len(got), PAUSE), flush=True)
    elif mode == 'frozen':
        sessions = until(lambda: media('MistSession'), 5, 'the recording has no session')
        send({output.pid}, signal.SIGSTOP)
        # The source keeps updating its own session.
        until(lambda: sessions - media('MistSession'), FREEZE_LIMIT, 'the session of the frozen recording did not end')
        assert 'Input closing' not in input_log(), 'the source or its buffer ended while the recording was frozen'
        send({output.pid}, signal.SIGCONT)
        status = output.wait(timeout=30)
        reason = (f.root / 'output.log').read_text(errors='replace')
        assert status and 'Logging unclean exit reason: the session of this recording ended' in reason, (
            'a recording that its session gave up on ended as complete', status)
        assert not recording.exists(), 'the incomplete recording was kept'
        print('PASS a frozen recording that lost its session failed', flush=True)
    elif mode in ('signal', 'stop-sessions'):
        if mode == 'signal':
            output.send_signal(signal.SIGTERM)
        else:
            f.request({'stop_sessions': f.stream})
        status = output.wait(timeout=30)
        assert not status, ('a recording that was stopped on purpose failed', status)
        assert 0 < len(packets(recording)) < SECONDS * RATE, 'the stopped recording was not kept'
        print('PASS a recording stopped on purpose by %s ended cleanly' % mode, flush=True)
    else:
        send(media('MistInMP4'), signal.SIGSTOP)
        started = time.monotonic()
        cycles = 0
        while 'no activity for' not in input_log():
            elapsed = time.monotonic() - started
            assert elapsed < IDLE_LIMIT, 'an idle buffer still runs after %.0fs' % elapsed
            send(buffers, signal.SIGSTOP)
            time.sleep(STALL)
            send(buffers, signal.SIGCONT)
            time.sleep(RUN)
            cycles += 1
        elapsed = time.monotonic() - started
        assert elapsed >= TIMEOUT - 5, 'the buffer stopped after only %.0fs' % elapsed
        print('PASS an idle buffer that was stopped %d times ended after %.0fs' % (cycles, elapsed), flush=True)
    success = True
finally:
    send(set(stopped), signal.SIGCONT)
    if not success:
        for name in ('input.log', 'output.log'):
            path = f.root / name
            if path.exists():
                print(name + '\n' + path.read_text(errors='replace')[-4000:], file=sys.stderr)
    f.close(failed=not success)
