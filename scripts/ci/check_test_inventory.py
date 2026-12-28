#!/usr/bin/env python3
"""Fail CI when required compiled regressions disappear from Meson's inventory."""
import json
from pathlib import Path
import shutil
import subprocess
import sys

build = Path(sys.argv[1])
for program in ('ffmpeg', 'ffprobe'):
    assert shutil.which(program), 'required media fixture executable is missing: ' + program
inventory = json.loads(subprocess.check_output(['meson', 'introspect', str(build), '--tests'], text=True))
names = {row['name'] for row in inventory}
modes = {'bandwidth', 'progressive-mp4', 'fragmented-mp4', 'fragmented-mp4-moof', 'record-mp4-no-b', 'record-mp4-av', 'record-mkv',
         'webrtc-idle', 'webrtc-reload', 'whep-idle-timer'}
if sys.platform.startswith('linux'):
    modes.add('whep')
required = {'Controller capacity lifecycle ' + mode for mode in modes}
required.update({
    'A change selects the tests that use what is built from it',
    'Upload containers preserve video codecs, surround audio and subtitle durations',
    'Matroska VOD retains embedded planar raw tracks',
    'Actual ProcAV resampler keeps changing EAC3 block sizes current before EOF',
    'Matroska subtitle BlockGroups preserve cue duration',
    'Matroska recordings retain subtitle cues while WebM excludes them',
    'Late subtitles survive an AV ladder and thumbnail processing',
    'Sparse subtitles declare recording headers before a three minute first cue',
    'Default Matroska output does not select subtitles',
    'MP4 tx3g cue text and timing survive Matroska recording',
    'Stored Matroska subtitles serve complete WebVTT over HTTP',
    'All eight orientations produce upright ladder and thumbnail pixels',
    'AAC channel layouts survive Opus processing at full duration',
    'Closed WHEP HTTP setup preserves the media inactivity reason',
    'Input buffer producer EOF lifecycle',
    'Processor output declarations leave no runtime heartbeat pages',
    'CPU 4K downscale retains fine detail above 40 dB',
    'Admitted 4K software encode retains threads lookahead and mbtree',
    'Canonical EAC-3 survives actual mp4 passthrough',
    'Canonical EAC-3 survives actual hls passthrough',
    'Live subtitles start without producer key flags',
    'Live zerolatency ignores admitted VOD lookahead',
    'Hardware decoder device and session failures remain retryable',
    'Premature MP4 sample order exhaustion fails loudly',
    'DTSC header length matches valid and partless track selection',
    'AAC mono stays mono through Opus processing',
    'A processing reader waits a full data wait after a feed pause ends',
    'The index only lists live frames that fit on their page',
    'Simulated live playback keeps GOPs larger than a live data page',
    'Simulated live Matroska playback keeps GOPs larger than a live data page',
    'Simulated live Matroska over HTTP keeps GOPs larger than a live data page',
    'Simulated live transport streams over HTTP keep GOPs larger than a live data page',
    'A recording that misses a refused frame fails',
    'A processing recording fails with a reason for every refused frame',
    'A complete processing recording ends cleanly',
    'A processing recording whose rendition was killed fails',
    'A processing recording whose rendition was stopped fails',
    'A processing recording whose rendition masks the source and was killed fails',
    'Reserved live pages fit the 32-bit sizes in the page list',
    'Live tracks with oversized data pages leave shared memory for other tracks',
    'Sources reach public hosts and their own host only',
    'A source cannot lead its input to local services or files',
    'An AV source cannot lead its input to local services',
    'Every process applies source_mask through the shared helper',
    'Inputs and libraries log source URLs without credentials or tokens',
    'Push targets are logged without keys',
    'A live HLS pull survives a stream that gets no track',
    'A TS recording of H264 repeating only its pps on keyframes plays back with video',
    'A TS recording of H264 repeating only its sps on keyframes plays back with video',
    'Header-only replies are complete after their headers',
    'A closed connection is noticed without reading from it',
    'Inputs advertise the index version they write and rebuild an outdated index',
    'Cancelling a seek to media that is not loaded stops its output',
    'The first viewer waits for a slow index and leaving stops the wait',
    'A buffer leaves out a limited time in which it did not run',
    'A shared page that cannot be created does not crash its writer',
    'The controller does not start without a trigger page',
    'Changing the triggers never hides a configured trigger',
    'A rolling restart never hides a configured trigger',
    'A new controller removes the triggers that are no longer configured',
    'Changing a stream never hides its configuration',
    'A rolling restart never hides a stream configuration',
    'A new controller removes the pages of streams that are no longer configured',
    'A stream page that cannot be replaced is written later',
    'A stream page stays in use while its new page cannot be written for a moment',
    'An outdated stream page is removed when its new page stays impossible to write',
    'Sources that open a port do not share it',
    'The controller API needs a login from every client',
    'Only a JSON POST creates the first API account',
    'The API WebSocket cannot create the first account',
    'MistUtilCertbot installs a certificate and its token allows nothing more',
    'A handed over HTTP request arrives whole and stays private',
    'A handed over HTTPS request arrives whole and stays private',
    'A handed over request can be larger than a pipe',
    'A connector that cannot start leaves no request behind',
    'A connector only reads the file of its own handover',
    'Only the program that a handover starts gets its file',
    'Media paths of the controller never reach the API or pass on its login',
    'A saved empty media token gives no access',
    'The values of a viewer reach only its own session, unchanged',
    'Only allowed programs run from the configuration',
    'A controller that waits for an input to start still stops',
    'Software AV1 encodes with SVT-AV1 when the build has it',
    'A source from the load balancer is used exactly as it was returned',
    'A processing recording survives a stop longer than the inactivity timeout',
    'An idle buffer that keeps being stopped still ends',
    'A frozen processing recording that loses its session fails',
    'A processing recording that is told to stop ends cleanly',
    'A processing recording whose session is told to stop ends cleanly',
    'TS container playback progressive-ac3',
    'TS container playback progressive-eac3',
    'TS container playback mkv-aac',
    'TS container playback mkv-ac3',
    'TS container playback mkv-eac3',
})
# Every invocation of a media-gated script must be present and produce a result,
# including modes beyond the named defect regressions above.
source = Path(__file__).resolve().parents[2]
gated_scripts = {path.name for path in (source / 'test').iterdir()
                 if path.suffix in ('.py', '.sh') and 'MIST_RUN_MEDIA_TESTS' in path.read_text(errors='replace')}
represented = set()
for row in inventory:
    scripts = {Path(arg).name for arg in row.get('cmd', [])
               if isinstance(arg, str) and arg.endswith(('.py', '.sh'))}
    gated = scripts & gated_scripts
    if gated:
        required.add(row['name'])
        represented.update(gated)
optional_scripts = set()
if not (build / 'MistProcONNX').exists():
    optional_scripts.update({'onnx_vod_recording_integration.sh', 'processing_graph_integration.sh'})
missing_scripts = sorted(gated_scripts - represented - optional_scripts)
assert not missing_scripts, 'media scripts are absent from the test inventory: ' + ', '.join(missing_scripts)
required.update({
    'AC3 header parsing does not copy remaining PES payload',
    'Matroska UTF8 subtitles retain the upstream input mapping',
    'RTMP enhanced audio advertises only codecs with packet writers',
    'Livepeer refuses transformed and unsupported sources before gateway contact',
    'Unknown private PIDs do not delay H264 AAC transport readiness',
    'Non-AV build registers media fixtures without missing dependencies',
    'Transport streams retain packet boundaries across 188 and 192 byte chunks',
    'AV codec mapping and surround channel layouts',
    'CUDA downloads preserve the actual software pixel format',
    'AV rotation scales display geometry and rotates planar and packed formats',
    'EAC-3 access units aggregate dependent substream channels',
    'Ending an idle HLS session closes the connection without an unrequested response',
})
if sys.platform.startswith('linux'):
    required.add('Detached Mist children fail the process audit')
    required.add('Process audit reaps adopted zombies while the test runs')
    required.add('Process audit bounds children that ignore stop signals')
    required.add('WebRTC signal handler owns the post-dup2 listener descriptor')
    required.add('A session that boots across a second boundary stays up')
    required.add('Live writers refuse frames and keep their index when shared memory runs out')
    required.add('A session waiting for a registration lock left taken stops on SIGTERM')
    required.add('WHIP offers get an answer or a logged refusal, and a passive offerer can publish')
required.update({
    'Sessions register on the statistics page a previous release created',
    'A controller start publishes a full-layout statistics segment beside the legacy page',
    'Drained retiring statistics segments close and are unlinked after the grace period',
    'A rolling restart finds every statistics segment through the index',
    'Sessions use the legacy statistics page until an index exists',
    'A closed statistics segment sends sessions to the current one',
    'The statistics index rejects invalid entries and torn reads',
    'Controller state pages with another layout are recreated',
    "A controller beside a previous release's pages keeps its sessions and its own layout",
    'Process pipes do not leak into unrelated executables',
    'Processor pipes do not survive unrelated child execs',
    'Processor pipes preserve child stdin when parent stdin is closed',
    'Process pipe probe retries interrupted reads',
})
required.update(['Reordered EBML frames retain PTS with monotonic nonnegative DTS', 'Audio resampler detects rate and equal-count speaker layout changes', 'EAC-3 decoder configurations retain all dependent substreams', 'Non-muxed CMAF EAC-3 waits for a complete decoder configuration', 'Live republish startup polls count missing logs numerically'])
required.add('DTSC key lookup past a live track end resolves to the newest key')
required.add('An SRT source read through srt-live-transmit follows the source address rules')
required.update({
    'A stream that starts without its configuration page still has its configured tags',
    'Non-DTSC bytes on the DTSC port are logged once with the peer address, not as a failure',
    'A file data page ends at a keyframe once it passes the byte cap, before twenty seconds',
    'An HLS segment whose media cannot be loaded answers 503, not an empty 200',
    'A file stream in 64 MiB of shared memory serves segments far apart without its input dying',
    'Every HLS segment of a large Matroska file arrives with all frames of its length',
    'A file reader waits for the rest of a page being loaded instead of reading on at the next page',
    'A recording from the stream head keeps the AAC priming packet',
    'A Matroska recording declares the AAC codec delay',
    'Release packages list every file with its SHA-256 hash',
    'An MP4 recording skips the AAC priming in its edit list',
    'Matroska input keeps the AAC codec delay as the track priming',
    'The FFMPEG process encodes a rendition',
    'The FFMPEG process encodes a rendition at its configured resolution',
    'The FFMPEG process builds a layer with a path longer than 255 bytes',
    'The FFMPEG process does not run ffmpeg where it is not allowed',
    'A processing recording keeps its hold when the stream configuration page is removed',
    'An input leaves its processing buffer at the end of its source while the stream configuration page is removed',
    'A stream started by stream key while its page is withdrawn does not run without its processes',
    'A plain live recording of a stream that lost frames finishes and reports them',
    'Live frames that are not stored count as lost',
    'A blocking send ends on a stop or a destination that accepts nothing for its stall limit',
    'A tag-filtered trigger fires when the stream tags cannot be read',
    'A VOD stream over HLS and DASH, in TS and in fMP4, plays every frame of every track to its end',
})
if sys.platform.startswith('linux'):
    required.add('The session of an input without a peer address looks up no host name')
    required.add('A request the controller hands over has no host name to look up')
    required.add('A ts-exec source into a processing stream waits for a slow recording where name lookups fail')
    required.update({
        'The sandbox helper confines reads, writes, the network and inherited descriptors',
        'Hardware device nodes stay usable in the sandbox of configured commands',
        'Configured commands run in their sandbox, which only refuses them when it is required',
        'With the network off the sandbox also refuses MPTCP sockets',
        'With the network off the sandbox also refuses io_uring',
        'The sandbox acts on kernels without Landlock or with older Landlock as its policy says',
        'Many threads start configured commands through their sandbox at once',
        'Tests side by side share no ports, shared memory, processes or temporary files',
    })
missing = sorted(required - names)
assert not missing, 'required regression tests are absent: ' + ', '.join(missing)
output = build / 'meson-logs' / 'ingest-capacity-test-inventory.json'
output.write_text(json.dumps(inventory, indent=2) + '\n')
print('CI inventory: %d total tests, %d controller capacity modes, all %d required regressions present' %
      (len(inventory), len(modes), len(required)))

exceptions = {
    'AV hardware orientation vt keeps all eight transforms on device':
        'Requires a macOS VideoToolbox hardware device; not registered on Linux.',
    'Hardware upload preserves pixel buffers retained by an encoder':
        'Requires a macOS VideoToolbox hardware frame pool; not registered on Linux.',
}
# Tests that need something of the kernel or the runner that a host may not have. Each may skip,
# but only with this exact reason on its output: a skip for any other reason still fails.
environment_skips = {
    'The sandbox helper confines reads, writes, the network and inherited descriptors': 'SKIP: the kernel has no Landlock',
    'Hardware device nodes stay usable in the sandbox of configured commands': 'SKIP: the kernel has no Landlock',
    'Configured commands run in their sandbox, which only refuses them when it is required':
        'SKIP: the kernel has no Landlock',
    'With the network off the sandbox also refuses MPTCP sockets': 'SKIP: the kernel has no Landlock',
    # Also where the runner's seccomp profile blocks io_uring, as Docker's default one does.
    'With the network off the sandbox also refuses io_uring':
        ('SKIP: the kernel has no Landlock', 'SKIP: io_uring is not available here'),
    'The sandbox acts on kernels without Landlock or with older Landlock as its policy says':
        'SKIP: the kernel has no Landlock',
    'Many threads start configured commands through their sandbox at once': 'SKIP: the kernel has no Landlock',
    'A file stream in 64 MiB of shared memory serves segments far apart without its input dying':
        'SKIP: no 64 MiB shared memory and no user namespace to mount one in',
    'Every HLS segment of a large Matroska file arrives with all frames of its length':
        'SKIP: no small shared memory and no user namespace to mount one in',
    # Needs the build directory of a previous release in MIST_PREVIOUS_BUILD.
    'A live stream keeps its outages when binaries of two builds share its metadata': 'SKIP: no previous build given',
}


def environment_skip(row):
    reasons = next((why for name, why in environment_skips.items() if row['name'].endswith(name)), ())
    output = row.get('stdout', '') + row.get('stderr', '')
    return any(reason in output for reason in ((reasons,) if isinstance(reasons, str) else reasons))


if '--results' in sys.argv:
    results = [json.loads(line) for line in (build / 'meson-logs' / 'testlog.json').read_text().splitlines() if line.strip()]
    for row in results:
        if row.get('result') == 'SKIP' and environment_skip(row):
            print('Accepted a skip for a missing kernel or runner feature: ' + row['name'])
    # Meson result names include the project and suite before the configured test name.
    leak_probe = 'Detached Mist children fail the process audit'
    leaked = [row['name'] for row in results
              if 'Test leaked adopted descendants:' in (row.get('stdout', '') + row.get('stderr', ''))
              and not row['name'].endswith(leak_probe)]
    assert not leaked, 'fixtures leaked child processes: ' + ', '.join(leaked)
    unclean = [row['name'] for row in results
               if 'Owned descendants survived cleanup:' in (row.get('stdout', '') + row.get('stderr', ''))]
    assert not unclean, 'fixture descendants survived cleanup: ' + ', '.join(unclean)
    skipped = [row['name'] for row in results if row.get('result') == 'SKIP' and
               (sys.platform.startswith('linux') or any(row['name'].endswith(name) for name in required)) and
               not any(row['name'].endswith(name) for name in exceptions) and not environment_skip(row)]
    assert not skipped, 'required media regressions silently skipped: ' + ', '.join(skipped)
    missing_results = [name for name in required if not any(row['name'].endswith(name) for row in results)]
    assert not missing_results, 'required regressions have no result: ' + ', '.join(missing_results)
    print('Required regression results contain no skipped or missing tests')
(build / 'meson-logs' / 'sanitizer-exceptions.json').write_text(json.dumps(exceptions, indent=2) + '\n')
