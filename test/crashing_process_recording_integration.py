#!/usr/bin/env python3
"""A configured process that keeps exiting does not hold the recordings of its stream.

A live stream has a Thumbs process configured whose executable exits with code 127 as soon as it
starts, as one whose libraries are missing does, so the buffer restarts it on every check. An RTMP
publisher sends a short stream and a DVR recorder, as FrameWorks starts one, records it to split TS
segments. The recording starts while the process keeps failing and covers the publish from the
moment the recorder connected: the stream is ready for it although the process never runs.

Usage: crashing_process_recording_integration.py BUILD_DIR FFMPEG
MIST_CRASH_PROC_BUFFER may name another MistInBuffer binary to run the stream with.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if os.environ.get("MIST_RUN_MEDIA_TESTS") != "1":
    print("set MIST_RUN_MEDIA_TESTS=1 to run the crashing process recording test")
    sys.exit(77)

build = Path(sys.argv[1]).resolve()
ffmpeg = sys.argv[2]
helper_root = Path(__file__).resolve().parent
if not (helper_root / 'controller_capacity_lifecycle_integration.py').exists():
    helper_root = build.parent / 'test'
sys.path.insert(0, str(helper_root))
from controller_capacity_lifecycle_integration import Fixture, free_port, until

PUBLISH, SPLIT = 20, 4
# The recorder connects about a second after the tracks appear; a segment boundary and the first
# keyframe can each cost up to a GOP at either end.
SLACK = 4

fixture = Fixture(build / 'MistController', ffmpeg)
success = False
private = None
try:
    # The buffer starts processes from its own directory, so the stream runs from a private copy of
    # the binaries with a failing MistProcThumbs.
    private = Path(tempfile.mkdtemp(prefix='crash-proc-', dir=build))
    (private / "lib").symlink_to(build / "lib", target_is_directory=True)
    (private / "subprojects").symlink_to(build / "subprojects", target_is_directory=True)
    for name in ('MistController', 'MistInBuffer', 'MistOutHTTP', 'MistOutHTTPTS', 'MistOutWebRTC', 'MistOutEBML',
                 'MistOutHLS', 'MistOutMP4', 'MistOutRTMP', 'MistSession', 'MistUtilLog', 'MistUtilNuke'):
        source = build / name
        if name == 'MistInBuffer' and os.environ.get('MIST_CRASH_PROC_BUFFER'):
            source = Path(os.environ['MIST_CRASH_PROC_BUFFER'])
        shutil.copy2(source, private / name)
    marker = fixture.root / 'thumbs-starts'
    fake = private / 'MistProcThumbs'
    fake.write_text('#!' + sys.executable + '\nimport os,sys\n'
                    'if "-j" in sys.argv or "--describe-outputs" in sys.argv: os.execv(' +
                    repr(str(build / 'MistProcThumbs')) + ',sys.argv)\n'
                    'open(' + repr(str(marker)) + ',"a").write("x")\n'
                    'sys.exit(127)\n')
    fake.chmod(0o755)
    fixture.controller = str(private / 'MistController')
    rtmp = free_port()
    fixture.start(streams_override={fixture.stream: {'source': 'push://', 'processes': [
        {'process': 'Thumbs', 'track_select': 'video=H264', 'thumb_width': 80, 'thumb_height': 80, 'interval': 1000}]}},
        extra_protocols=[{'connector': 'RTMP', 'interface': '127.0.0.1', 'port': rtmp}])
    fixture.streams.add(fixture.stream)
    dvr = fixture.root / 'dvr'
    (dvr / 'segments').mkdir(parents=True)
    playlist = dvr / 'rec.m3u8'
    publisher = subprocess.Popen([ffmpeg, '-v', 'error', '-re', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=10',
                                  '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', str(PUBLISH),
                                  '-c:v', 'libx264', '-threads', '1', '-preset', 'ultrafast', '-tune', 'zerolatency',
                                  '-g', '10', '-c:a', 'aac', '-f', 'flv',
                                  'rtmp://127.0.0.1:%d/live/%s' % (rtmp, fixture.stream)],
                                 env=fixture.tool_env, stdout=fixture.log, stderr=subprocess.STDOUT)
    published = time.monotonic()
    fixture.children.append(publisher)
    # The process starts once the publisher's video carries data.
    until(lambda: marker.exists() and len(marker.read_text()) >= 3, 15, 'the Thumbs process was not restarted')
    # A DVR push as FrameWorks starts it (api_sidecar dvrTargetURI).
    target = (str(dvr / 'segments' / 'seg$segmentCounter.ts') + '?m3u8=../rec.m3u8&audio=source&video=source'
              '&subtitle=none&meta=none&unmask=1&split=%d&append=1&noendlist=1&nounlink=1' % SPLIT)
    recorded_from = time.monotonic() - published
    with (fixture.root / 'recording.log').open('wb') as log:
        recorder = subprocess.Popen([str(private / 'MistOutHTTPTS'), '--debug', '4', '-s', fixture.stream, target],
                                    env=fixture.env, stdout=log, stderr=subprocess.STDOUT)
        fixture.children.append(recorder)
        publisher.wait(timeout=PUBLISH + 30)
        recorder.wait(timeout=90)
    starts = len(marker.read_text())
    assert starts >= 10, ('the Thumbs process did not keep failing while the stream ran', starts)
    assert playlist.exists(), 'the recording wrote no playlist: it never started while the process kept failing'
    text = playlist.read_text()
    durations = [float(line.split(':', 1)[1].split(',')[0]) for line in text.splitlines() if line.startswith('#EXTINF:')]
    expected = PUBLISH - recorded_from
    assert durations and sum(durations) >= expected - SLACK, (
        'the recording holds %.1f s of the %.1f s published after the recorder connected' % (sum(durations), expected),
        text)
    print('PASS the recording holds %.1f s of %.1f s while the process failed %d times' %
          (sum(durations), expected, starts), flush=True)
    success = True
finally:
    if fixture.process and fixture.group is None:
        fixture.group = fixture.process.pid
    try:
        fixture.close(failed=not success)
    finally:
        if private is not None:
            shutil.rmtree(private)
