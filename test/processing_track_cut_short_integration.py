#!/usr/bin/env python3
"""A processing recording that misses the end of a rendition fails, and names that rendition.

A processing stream feeds its source in real time to two H264 renditions, and a recording writes
the source and both renditions. "complete" lets every rendition run to the end of the source: the
recording ends cleanly and keeps its file. "killed" kills one rendition's process and "stopped"
stops it with a signal, a few seconds into the source; "masked" kills it while the renditions hide
the source video from the recording, so the recording does not write that source itself. No
process is restarted, so that
rendition ends seconds before the source while the recording plays the rest of the stream to its
end. The recording must fail with TRACK_CUT_SHORT, in its exit and in RECORDING_END, name the
rendition, and leave no file.
"""
import http.server
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
from controller_capacity_lifecycle_integration import Fixture, process_table, until

SECONDS = 12
CUT_AFTER = 3  # Seconds of the source a rendition gets before its process ends.
HEIGHTS = (144, 120)

mode = sys.argv[1]
build, ffmpeg, ffprobe = Path(sys.argv[2]).resolve(), sys.argv[3], sys.argv[4]
ended = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        ended.append(self.rfile.read(int(self.headers.get('Content-Length', 0))).decode(errors='replace').split('\n'))
        self.send_response(200)
        self.send_header('Content-Length', '4')
        self.end_headers()
        self.wfile.write(b'true')


def rendition_processes(height):
    """The MistProcAV processes of this stream that encode the rendition of this height."""
    found = set()
    for pid, (_, _, state, command) in process_table().items():
        if not command:
            try:
                command = Path('/proc/%d/cmdline' % pid).read_bytes().replace(b'\0', b' ').decode(errors='replace')
            except OSError:
                continue
        if state.startswith('Z') or str(build / 'MistProcAV') not in command or f.stream not in command:
            continue
        if '"x%d"' % height in command or '"resolution":"x%d"' % height in command.replace(' ', ''):
            found.add(pid)
    return found


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
server.daemon_threads = True
threading.Thread(target=server.serve_forever, daemon=True).start()
f = Fixture(build / 'MistController', ffmpeg)
f.env['UDP_API'] = 'udp://127.0.0.1:0'
f.streams.add(f.stream)
success = False
try:
    source = f.root / 'source.mp4'
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=24', '-f', 'lavfi',
                    '-i', 'sine=frequency=440:sample_rate=48000', '-t', str(SECONDS), '-c:v', 'libx264', '-preset',
                    'ultrafast', '-bf', '0', '-g', '24', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-movflags', '+faststart',
                    str(source)], check=True, env=f.tool_env, timeout=60)
    ladder = [{'process': 'AV', 'codec': 'H264', 'resolution': 'x%d' % height, 'bitrate': 200000,
               'track_select': 'video=maxbps&audio=none&subtitle=none&meta=none', 'accel': 'sw', 'preset': 'ultrafast',
               'gopsize': 24, 'restart_type': 'disabled'} for height in HEIGHTS]
    if mode == 'masked':
        # The renditions hide the source video from the recording, as an upload ladder does.
        for rung in ladder:
            rung.update({'source_mask': 4, 'target_mask': 3})
    f.start(streams_override={f.stream: {'source': str(source), 'process_controlled_realtime': True, 'realtime_speed': 1,
                                         'processes': ladder}},
            triggers_override={'RECORDING_END': [{'handler': 'http://127.0.0.1:%d/' % server.server_address[1],
                                                  'sync': False, 'streams': []}]})
    with (f.root / 'input.log').open('wb') as log:
        f.children.append(subprocess.Popen([str(build / 'MistInMP4'), '-g', '4', '-r', '-s', f.stream, str(source)],
                                           env=f.env, stdout=log, stderr=subprocess.STDOUT))
    until(lambda: 'VoD metadata has' in (f.root / 'input.log').read_text(errors='replace'), 15, 'the input never started')
    recording = f.root / 'recording.mkv'
    with (f.root / 'output.log').open('wb') as log:
        output = subprocess.Popen([str(build / 'MistOutEBML'), '-s', f.stream,
                                   str(recording) + '?video=all&audio=all&subtitle=all&meta=all'],
                                  env=f.env, stdout=log, stderr=subprocess.STDOUT)
        f.children.append(output)
    until(lambda: recording.exists() and recording.stat().st_size, 30, 'the recording never started')
    cut = rendition_processes(HEIGHTS[0])
    assert len(cut) == 1, ('expected one process for the %dp rendition' % HEIGHTS[0], cut)
    if mode != 'complete':
        time.sleep(CUT_AFTER)
        os.kill(next(iter(cut)), signal.SIGTERM if mode == 'stopped' else signal.SIGKILL)
    status = output.wait(timeout=SECONDS + 60)
    until(lambda: any(payload[0] == f.stream for payload in ended), 10, 'RECORDING_END was not sent')
    payload = next(payload for payload in ended if payload[0] == f.stream)
    reason, detail = payload[10], payload[11]
    output_log = (f.root / 'output.log').read_text(errors='replace')
    if mode == 'complete':
        assert status == 0 and reason == 'CLEAN_EOF', ('a complete processing recording must end cleanly', status, payload)
        probe = json.loads(subprocess.check_output([ffprobe, '-v', 'error', '-show_streams', '-of', 'json', str(recording)],
                                                   env=f.tool_env, timeout=60))
        heights = sorted(s['height'] for s in probe['streams'] if s['codec_type'] == 'video')
        assert heights == sorted(HEIGHTS + (180,)), probe
        print('PASS a complete processing recording ends with CLEAN_EOF', flush=True)
    else:
        assert reason == 'TRACK_CUT_SHORT', (
            'a processing recording that misses the end of a rendition must not end as %s' % reason, status, payload)
        assert status == 1, ('the recording must exit with a failure', status)
        assert 'H264' in detail and 'x%d' % HEIGHTS[0] in detail, ('the reason must name the rendition', detail)
        assert 'Logging unclean exit reason: ' + detail in output_log, 'the unclean exit was not logged'
        assert not recording.exists(), 'the incomplete recording was kept'
        # A masked source video leaves the recording once the renditions mask it.
        originals = [t for t in json.loads(payload[12])['tracks'] if t.get('type') == 'video' and 'source' not in t]
        source_end = max([t.get('written_lastms', 0) for t in originals] or [0])
        assert (source_end > (SECONDS - 2) * 1000) == (mode != 'masked'), (
            'the recording must hold the source video to its end unless it is masked', originals)
        what = {'killed': 'killed', 'stopped': 'stopped', 'masked': 'killed while it masks the source'}[mode]
        print('PASS a processing recording whose rendition was %s fails: %s' % (what, detail), flush=True)
    success = True
finally:
    if not success:
        for name in ('output.log', 'input.log'):
            if (f.root / name).exists():
                print(name + '\n' + (f.root / name).read_text(errors='replace')[-6000:], file=sys.stderr)
        print('RECORDING_END payloads', ended, file=sys.stderr)
    server.shutdown()
    f.close(failed=not success)
