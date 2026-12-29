# On Linux isolated_test.py gives every test its own network, shared memory, processes and temporary
# folder. A test that needs that to run beside others sets `is_parallel: test_isolation`, so it runs
# alone where namespaces are not available. A test that judges how long something takes, or that
# needs the network of the host, always runs alone, after the others.
test_isolation = false
if host_machine.system() == 'linux'
  isolation_probe = run_command(find_program('python3'), files('isolated_test.py'), '--probe', check: false)
  test_isolation = isolation_probe.returncode() == 0
  message('Tests run side by side in namespaces: ' + (test_isolation ? 'YES' : 'NO, ' + (isolation_probe.stdout() + isolation_probe.stderr()).strip()))
endif
after_parallel = -10
host_network = {'MIST_TEST_HOST_NETWORK': '1'}

# Testing binaries that are not unit tests, but intended for manual use
convertertest = executable('convertertest', 'converter.cpp', header_tgts, dependencies: libmist_dep)
urireadertest = executable('urireadertest', 'urireader.cpp', header_tgts, dependencies: libmist_dep)
resolvetest = executable('resolvetest', 'resolve.cpp', header_tgts, dependencies: libmist_dep)
streamstatustest = executable('streamstatustest', 'status.cpp', header_tgts, dependencies: libmist_dep)
websockettest = executable('websockettest', 'websocket.cpp', header_tgts, dependencies: libmist_dep)

# Actual unit tests
httprangetest = executable('httprangetest', 'http_range_unit.cpp')
test('HTTP single byte ranges validate bounds and suffixes', httprangetest, suite: 'HTTP')

if meson.version().version_compare('>=1.11.0')
  test('Redirecting log messages produces no error', exec_tgts.get('MistUtilLog'), suite:'Logs', args: ['BadBinary'], expected_fail: true)
else
  test('Redirecting log messages produces no error', exec_tgts.get('MistUtilLog'), suite:'Logs', args: ['BadBinary'], should_fail: true)
endif

downloadertest = executable('downloadertest', 'downloader.cpp', header_tgts, dependencies: libmist_dep)
test('event-looped non-blocking', downloadertest, args: ['AUTO'], env: {'EVENTLOOP':'1'}, suite: 'Downloader')
test('blocking', downloadertest, args: ['AUTO'], suite: 'Downloader')

downloaderregressiontest = executable('downloaderregressiontest', 'downloader_regression.cpp', header_tgts,
                                      dependencies: libmist_dep)
test('connection reuse and POST phase classification', downloaderregressiontest, suite: 'Downloader')

urireaderrangetest = executable('urireaderrangetest', 'urireader_range_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('URIReader seeks to the end without a range request and leaves an absent optional resource alone',
     urireaderrangetest, suite: 'Downloader')

socketresolvetest = executable('socketresolvetest', 'socket_resolve_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('Socket name resolution retries temporary resolver failures', socketresolvetest, suite: 'Sockets')

socketblockedsendtest = executable('socketblockedsendtest', 'socket_blocked_send_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('A blocking send keeps calling back while its destination reads nothing', socketblockedsendtest,
     suite: 'Sockets')

socketsendstalltest = executable('socketsendstalltest', 'socket_send_stall_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('A blocking send ends on a stop or a destination that accepts nothing for its stall limit',
     socketsendstalltest, suite: 'Sockets', timeout: 90)

sourceaddresstest = executable('sourceaddresstest', 'source_address_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Sources reach public hosts and their own host only', sourceaddresstest, env: host_network, suite: 'HTTP',
     is_parallel: false, priority: after_parallel)
if exec_tgts.has_key('MistInTS')
  test('An SRT source read through srt-live-transmit follows the source address rules', find_program('python3'),
       args: [files('input_srt_source_address_integration.py'), meson.project_build_root()],
       depends: [exec_tgts['MistInTS']], suite: 'SRT', timeout: 60, is_parallel: test_isolation)
endif

pushtargetpolicytest = executable('pushtargetpolicytest', 'push_target_policy_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Pushes reach the destinations their stream allows', pushtargetpolicytest, env: host_network, suite: 'HTTP')

logtargettest = executable('logtargettest', 'log_target_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Push targets are logged without keys', logtargettest, suite: 'HTTP')

httpheadresponsetest = executable('httpheadresponsetest', 'http_head_response_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Header-only replies are complete after their headers', httpheadresponsetest, suite: 'HTTP')

socketpeerclosedtest = executable('socketpeerclosedtest', 'socket_peer_closed_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('A closed connection is noticed without reading from it', socketpeerclosedtest, suite: 'Sockets')
socketfailedsendtest = executable('socketfailedsendtest', 'socket_failed_send_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('A write to a peer that is gone closes the connection and queues nothing', socketfailedsendtest, suite: 'Sockets')
socketsendordertest = executable('socketsendordertest', 'socket_send_order_unit.cpp', header_tgts,
                                 dependencies: [libmist_dep, dependency('threads')])
test('Bytes a connection queued go out before a later blocking send', socketsendordertest, suite: 'Sockets')

udpsendsockettest = executable('udpsendsockettest', 'udp_send_socket_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('UDP API and push send sockets are connected to their destination instead of sitting on the wildcard address',
     udpsendsockettest, suite: 'Sockets')

udpephemeralporttest = executable('udpephemeralporttest', 'udp_ephemeral_port_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Ephemeral UDP ports are never shared with a socket that already holds them', udpephemeralporttest,
     suite: 'Sockets')

udpfamilyswitchtest = executable('udpfamilyswitchtest', 'udp_family_switch_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('A UDP socket switching address family keeps its bound port, address and broadcast flag', udpfamilyswitchtest,
     suite: 'Sockets')

urireaderregressiontest = executable('urireaderregressiontest', 'urireader_regression.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('terminal ranged response can be reopened', urireaderregressiontest, suite: 'URIReader')

urireaderbinarytest = executable('urireaderbinarytest', 'urireader_binary.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('binary mode preserves HTTP response framing', urireaderbinarytest, suite: 'URIReader', timeout: 15)

externalwritertest = executable('externalwritertest', 'external_writer_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('External DTSC writers finish uploads before closing', externalwritertest, suite: 'Writers')

livepeerrequesttest = executable('livepeerrequesttest', 'livepeer_request_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('Livepeer transcode request and retry policy', livepeerrequesttest, suite: 'Livepeer')

livepeerordertest = executable('livepeerordertest', 'livepeer_order_unit.cpp')
test('Livepeer responses cannot complete out of segment order', livepeerordertest, suite: 'Livepeer')

livepeerprocstateprobe = executable('livepeerprocstateprobe', 'livepeer_proc_state_probe.cpp', header_tgts,
                                    dependencies: libmist_dep)
metakeepawayprobe = executable('metakeepawayprobe', 'meta_keepaway_probe.cpp', header_tgts,
                               dependencies: libmist_dep)

configsignaltest = executable('configsignaltest', 'config_signal_unit.cpp', header_tgts,
                              dependencies: libmist_dep)
test('Config activation preserves diagnostic signal contracts', configsignaltest, suite: 'Runtime')

logrecordatomictest = executable('logrecordatomictest', 'log_record_atomic_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('Log records of concurrent processes never interleave', logrecordatomictest, suite: 'Runtime')
configintegerbooltest = executable('configintegerbooltest', 'config_integer_bool_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('An option that takes a number reads as false at 0', configintegerbooltest, suite: 'Runtime')
if exec_tgts.has_key('MistOutRTMP') and exec_tgts.has_key('MistInBuffer') and exec_tgts.has_key('MistUtilLog')
  test('A stand-alone process logs up to its exit and is not killed by its log child', find_program('python3'),
       args: [files('log_child_exit_integration.py'), exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistInBuffer')],
       depends: [exec_tgts.get('MistUtilLog')], suite: 'Runtime', timeout: 120)
endif

controllerlogthreadtest = executable('controllerlogthreadtest', 'controller_log_thread_unit.cpp',
                                     header_tgts, dependencies: libmist_dep)
test('Controller log thread joins on every scope exit', controllerlogthreadtest, suite: 'Controller')

pushcontrolrequesttest = executable('pushcontrolrequesttest', 'push_control_request_unit.cpp',
                                    header_tgts, dependencies: libmist_dep)
test('Controller routes push kill and reinitialize requests', pushcontrolrequesttest, suite: 'Controller')

foghornunittest = executable('foghornunittest', 'foghorn_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Foghorn packets and relay announcements', foghornunittest, suite: 'Foghorn')
test('Foghorn local relay traversal', foghornunittest,
     args: ['relay', exec_tgts.get('MistUtilFoghorn'), find_program('python3'),
            meson.project_source_root() / 'test/test_ports.py'],
     suite: 'Foghorn', timeout: 30)

if have_srt
  srtrendezvoustest = executable('srtrendezvoustest', 'srt_rendezvous_unit.cpp', header_tgts,
                                 dependencies: [libmist_srt_dep, libmist_dep, libsrt])
  if host_machine.system() == 'linux'
    test('SRT adopts punched UDP sockets for rendezvous', srtrendezvoustest, suite: 'Foghorn', timeout: 15)
  endif
  srtlistenerpeertest = executable('srtlistenerpeertest', 'srt_listener_peer_socket_unit.cpp', header_tgts,
                                   dependencies: [libmist_srt_dep, libmist_dep, libsrt])
  test('An SRT listener\'s per-peer connected socket accepts a caller', srtlistenerpeertest, suite: 'SRT',
       timeout: 30)
  srtclosetailtest = executable('srtclosetailtest', 'srt_close_tail_unit.cpp', header_tgts,
                                dependencies: [libmist_srt_dep, libmist_dep, libsrt])
  test('An SRT push that closes after its last payload delivers every payload to the input read loop',
       srtclosetailtest, args: ['input'], suite: 'SRT', timeout: 30)
  test('An SRT push that closes after its last payload delivers every payload to the output read loop',
       srtclosetailtest, args: ['output'], suite: 'SRT', timeout: 30)
endif

tspackettest = executable('tspackettest', 'ts_packet_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Opus MPEG-TS descriptor payload', tspackettest, suite: 'MPEG-TS')
test('Large PMTs retain complete entries in their first packet', tspackettest, args: ['large-pmt'], suite: 'MPEG-TS')
test('Malformed TS adaptation fields and PAT pointers stay in bounds', tspackettest, args: ['malformed'], suite: 'MPEG-TS')
test('Malformed TS adaptation fields on a PES PID stay in bounds', tspackettest, args: ['malformed-pes'], suite: 'MPEG-TS')

embeddedframetest = executable('embeddedframetest', 'dtsc_embedded_frames_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('Embedded frame storage fills and wraps safely', embeddedframetest, suite: 'DTSC')

dtscboundstest = executable('dtscboundstest', 'dtsc_bounds_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC data and headers stay within the memory they have', dtscboundstest, suite: 'DTSC', timeout: 120)

dtscunixzerotest = executable('dtscunixzerotest', 'dtsc_unixzero_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC preserves the authoritative Unix clock for live DVR', dtscunixzerotest, suite: 'DTSC')

commsrollinglayouttest = executable('commsrollinglayouttest', 'comms_rolling_layout_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Sessions register on the statistics page a previous release created', commsrollinglayouttest, suite: 'Comms', is_parallel: test_isolation)
commsstatssegmentstest = executable('commsstatssegmentstest', 'comms_stats_segments_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('A controller start publishes a full-layout statistics segment beside the legacy page', commsstatssegmentstest,
     args: ['legacy-start'], suite: 'Comms', is_parallel: test_isolation)
test('Drained retiring statistics segments close and are unlinked after the grace period', commsstatssegmentstest,
     args: ['retire'], suite: 'Comms', is_parallel: test_isolation)
test('A rolling restart finds every statistics segment through the index', commsstatssegmentstest,
     args: ['restart'], suite: 'Comms', is_parallel: test_isolation)
test('Sessions use the legacy statistics page until an index exists', commsstatssegmentstest,
     args: ['no-index'], suite: 'Comms', is_parallel: test_isolation)
test('A closed statistics segment sends sessions to the current one', commsstatssegmentstest,
     args: ['closed'], suite: 'Comms', is_parallel: test_isolation)
test('The statistics index rejects invalid entries and torn reads', commsstatssegmentstest,
     args: ['index'], suite: 'Comms', is_parallel: test_isolation)
controllerstatepagetest = executable('controllerstatepagetest', 'controller_state_page_unit.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('Controller state pages with another layout are recreated', controllerstatepagetest, suite: 'Comms',
     is_parallel: test_isolation)

dtscresumetest = executable('dtscresumetest', 'dtsc_resume_unit.cpp', header_tgts, dependencies: libmist_dep)
dtscbitratetest = executable('dtscbitratetest', 'dtsc_bitrate_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Tracks report a bitrate before their first fragment closes', dtscbitratetest, suite: 'DTSC')
dtscjittersourcetest = executable('dtscjittersourcetest', 'dtsc_jitter_source_clock_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Process tracks measure jitter against their source, not its silences', dtscjittersourcetest, suite: 'DTSC')
dtscoutputkeytest = executable('dtscoutputkeytest', 'dtsc_output_key_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Process outputs resume by output key only', dtscoutputkeytest, suite: 'DTSC')
dtscreservedoutputtest = executable('dtscreservedoutputtest', 'dtsc_reserved_output_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('Process outputs claim their reserved tracks by key', dtscreservedoutputtest, suite: 'DTSC')
dtsclockbudgettest = executable('dtsclockbudgettest', 'dtsc_track_list_lock_budget_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('Only appending, growing and claiming take the track list lock', dtsclockbudgettest, suite: 'DTSC')
dtsclistwritetest = executable('dtsclistwritetest', 'dtsc_track_list_write_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('Every write to a shared track list survives another process growing it', dtsclistwritetest, suite: 'DTSC',
     timeout: 60)
dtscprocessoutputstest = executable('dtscprocessoutputstest', 'dtsc_process_outputs_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('Output keys and resume holds survive the track list growing', dtscprocessoutputstest, suite: 'DTSC')
test('A reconnect resumes the tracks it left', dtscresumetest, suite: 'DTSC')

inputtstest = executable('inputtstest', ['input_ts_unit.cpp', '../src/input/input.cpp',
                                        '../src/input/input_ts.cpp', io_cpp],
                         header_tgts, dependencies: libmist_dep)
test('Short MPEG-TS input flushes its final PES', inputtstest, suite: 'MPEG-TS')

inputebmltest = executable('inputebmltest', ['input_ebml_unit.cpp', '../src/input/input.cpp',
                                            '../src/input/input_ebml.cpp', io_cpp],
                           header_tgts, dependencies: libmist_dep)
test('Live EBML timestamps follow the server clock', inputebmltest, suite: 'EBML')

inputebmlseektest = executable('inputebmlseektest', ['input_ebml_seek_unit.cpp', '../src/input/input.cpp',
                                                    '../src/input/input_ebml.cpp', io_cpp],
                               header_tgts, dependencies: libmist_dep)
test('EBML seek starts every track at its own first data', inputebmlseektest, suite: 'EBML')

ebmlmalformedblocktest = executable('ebmlmalformedblocktest', ['ebml_malformed_block_unit.cpp', '../src/input/input.cpp',
                                                              '../src/input/input_ebml.cpp', io_cpp],
                                    header_tgts, dependencies: libmist_dep)
test('Malformed EBML blocks and elements never reach past their bytes', ebmlmalformedblocktest, suite: 'EBML')

inputhlstest = executable('inputhlstest', ['input_hls_unit.cpp', '../src/input/input.cpp',
                                          '../src/input/input_hls.cpp', io_cpp],
                          header_tgts, dependencies: libmist_dep)
test('Live HLS segment snapshots survive playlist rotation', inputhlstest, suite: 'HLS')

sdpanswertest = executable('sdpanswertest', 'sdp_answer_unit.cpp', header_tgts, dependencies: libmist_dep)
test('WebRTC SDP answer media and BUNDLE selection', sdpanswertest, suite: 'WebRTC')

sdpudpportstest = executable('sdpudpportstest', 'sdp_udp_ports_unit.cpp', header_tgts, dependencies: libmist_dep)
test('The search for UDP ports ends, also without a destination', sdpudpportstest, suite: 'Sockets', timeout: 30)

webrtcoutputpolicytest = executable('webrtcoutputpolicytest', 'webrtc_output_policy_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('WebRTC output track and playhead policy', webrtcoutputpolicytest, suite: 'WebRTC')

webrtcsessionrelaytest = executable('webrtcsessionrelaytest', 'webrtc_session_relay_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('WebRTC session relay is connected to its group instead of sitting on the wildcard address',
     webrtcsessionrelaytest, suite: 'WebRTC')

trackselectiontest = executable('trackselectiontest', 'track_selection_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('Track comparators keep image tracks separate from video renditions', trackselectiontest, suite: 'Streams')

thumbnailartifactstest = executable('thumbnailartifactstest',
                                    files('thumbnail_artifacts_unit.cpp',
                                          '../src/process/thumbnail_artifacts.cpp'),
                                    header_tgts, dependencies: libmist_dep)
test('Thumbnail artifacts stage before atomic replacement', thumbnailartifactstest, suite: 'Processing')

jpegframingtest = executable('jpegframingtest',
                             files('jpeg_framing_unit.cpp', '../src/output/jpeg_framing.cpp'))
test('JPEGReceiver frames fragmented and concatenated JPEG streams', jpegframingtest,
     suite: 'JPEGReceiver')

mp4trackheadertest = executable('mp4trackheadertest', 'mp4_track_header_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('MP4 track timing validation and composition rebase', mp4trackheadertest, suite: 'MP4')

inputmp4retrytest = executable('inputmp4retrytest',
                               files('input_mp4_retry_unit.cpp', '../src/input/input.cpp',
                                     '../src/input/input_mp4.cpp', '../src/io.cpp'),
                               header_tgts,
                               dependencies: libmist_dep)
test('MP4 input retries incomplete ranged reads', inputmp4retrytest, suite: 'MP4')

vodpagelayouttest = executable('vodpagelayouttest',
                               files('vod_page_layout_unit.cpp', '../src/input/input.cpp', '../src/io.cpp'),
                               header_tgts,
                               dependencies: libmist_dep)
test('A file data page ends at a keyframe once it passes the byte cap, before twenty seconds', vodpagelayouttest,
     suite: 'DTSC')

if host_machine.system() == 'linux'
  clockstep_preload = shared_module('clockstep_preload', 'clock_step_preload.cpp',
                                    dependencies: ccpp.find_library('dl', required: false))
  sessionsecondboundarytest = find_program('session_start_second_boundary_integration.sh')
  test('A session that boots across a second boundary stays up', sessionsecondboundarytest,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistSession'), clockstep_preload],
       suite: 'Controller', timeout: 30, is_parallel: test_isolation)
  sessionstoplocktest = find_program('session_stop_registration_lock_integration.sh')
  test('A session waiting for a registration lock left taken stops on SIGTERM', sessionstoplocktest,
       args: [exec_tgts.get('MistSession'), commsstatssegmentstest],
       suite: 'Comms', timeout: 30, is_parallel: test_isolation)
endif

ffmpeg_program = find_program('ffmpeg', required: false)
if host_machine.system() == 'linux' and ffmpeg_program.found()
  # The helper is preloaded into programs without a sanitizer too, such as python3 and ffmpeg, so it
  # carries no sanitizer calls of its own.
  resolverunavailable_preload = shared_module('resolverunavailable_preload', 'resolver_unavailable_preload.cpp',
                                              cpp_args: '-fno-sanitize=all',
                                              dependencies: ccpp.find_library('dl', required: false))
  test('The session of an input without a peer address looks up no host name', find_program('python3'),
       args: [files('session_without_peer_integration.py'), meson.project_build_root(), ffmpeg_program,
              resolverunavailable_preload],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInTS'), exec_tgts.get('MistInBuffer'),
                 exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke')],
       suite: 'Controller', timeout: 90, is_parallel: test_isolation)
endif
ffprobe_program = find_program('ffprobe', required: false)
startup_timeout_program = find_program('timeout', 'gtimeout', required: false)
if startup_timeout_program.found()
  inputstartfailuretest = find_program('input_start_failure_integration.sh')
  test('Input startup failures publish specific exit reasons', inputstartfailuretest,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
              exec_tgts.get('MistInRawGenerator'), startup_timeout_program],
       suite: 'Inputs', timeout: 60, is_parallel: test_isolation)
  controllerstartupstoptest = find_program('controller_startup_stop_integration.sh')
  test('A controller told to stop during startup stops', controllerstartupstoptest,
       args: [exec_tgts.get('MistController')],
       suite: 'Controller', timeout: 30, is_parallel: test_isolation)
  nuke_verbose_fixture = executable('nuke_verbose_fixture', 'nuke_verbose_fixture.cpp', header_tgts,
                                      dependencies: libmist_dep)
  nukerestarttest = find_program('nuke_restart_integration.sh')
  test('A nuke leaves a stream generation that started during it alone', nukerestarttest,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
              nuke_verbose_fixture, startup_timeout_program],
       suite: 'Inputs', timeout: 30, is_parallel: test_isolation)
  nukerestartwaittest = find_program('nuke_restart_wait_integration.sh')
  test('A nuke holds its stream at shutting down until it is done', nukerestartwaittest,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
              nuke_verbose_fixture, startup_timeout_program],
       suite: 'Inputs', timeout: 30, is_parallel: test_isolation)
endif
if ffmpeg_program.found() and ffprobe_program.found()
  bframecliptest = find_program('bframe_clip_integration.sh')
  test('B-frame MP4 clips preserve their presentation interval', bframecliptest,
       args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
              exec_tgts.get('MistInMP4'), exec_tgts.get('MistOutMP4'),
              exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
              exec_tgts.get('MistUtilNuke')],
       suite: 'MP4', timeout: 90, is_parallel: test_isolation)
  if startup_timeout_program.found()
    bootingsegmenttest = find_program('booting_buffer_segment_integration.sh')
    test('Segmented recordings started before the buffer begin with a whole first segment', bootingsegmenttest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), startup_timeout_program],
         suite: 'Streams', timeout: 60, is_parallel: test_isolation)
  endif
  liveebmlrecordingtest = find_program('live_ebml_recording_integration.sh')
  test('Live EBML recordings finalize complete clusters', liveebmlrecordingtest,
       args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
              exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
              exec_tgts.get('MistOutEBML'), exec_tgts.get('MistSession'),
              exec_tgts.get('MistUtilLog'), exec_tgts.get('MistUtilNuke')],
       suite: 'EBML', timeout: 90, is_parallel: test_isolation)
  foreach parameter_set : ['pps', 'sps']
    test('A TS recording of H264 repeating only its ' + parameter_set + ' on keyframes plays back with video',
         find_program('python3'),
         args: [files('ts_parameter_sets_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program,
                parameter_set],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInFLV'), exec_tgts.get('MistInHLS'),
                   exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistOutEBML'), exec_tgts.get('MistSession'),
                   exec_tgts.get('MistUtilNuke')],
         suite: 'TS', timeout: 180, is_parallel: test_isolation)
  endforeach
  foreach video_timing : ['late', 'header-first', 'early-end', 'vod-gaps']
    test('A TS recording and its Matroska remux keep all media with ' + video_timing + ' video',
         find_program('python3'),
         args: [files('dvr_late_video_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program,
                video_timing],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistInFLV'),
                   exec_tgts.get('MistInHLS'), exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistOutHTTP'),
                   exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistOutEBML'), exec_tgts.get('MistSession'),
                   exec_tgts.get('MistUtilNuke')],
         suite: 'TS', timeout: 240, is_parallel: test_isolation)
  endforeach
  ebmlseekintegrationtest = find_program('ebml_seek_integration.sh')
  test('EBML audio ahead of video loads from its first packet', ebmlseekintegrationtest,
       args: [ffmpeg_program, inputebmlseektest], suite: 'EBML', timeout: 60)
  test('EBML inputs read by a header of other bytes lose packets but never crash',
       find_program('ebml_mismatched_header_integration.sh'),
       args: [ffmpeg_program, ebmlmalformedblocktest], suite: 'EBML', timeout: 300)
  timeout_program = find_program('timeout', 'gtimeout', required: false)
  if timeout_program.found()
    staledtshtest = find_program('stale_dtsh_integration.sh')
    test('MP4 input regenerates stale DTSH sidecars', staledtshtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistOutMP4'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'MP4', timeout: 120, is_parallel: test_isolation)
    dtshintegritytest = find_program('dtsh_sidecar_integrity_integration.sh')
    test('Inputs use DTSH sidecars that describe their source and write them whole', dtshintegritytest,
         args: [ffmpeg_program, exec_tgts.get('MistController'), exec_tgts.get('MistInMP4'), timeout_program],
         suite: 'MP4', timeout: 120, is_parallel: test_isolation)
    test('Inputs regenerate a cached header read from a URL that does not describe their source',
         find_program('dtsh_url_mismatch_integration.sh'),
         args: [ffmpeg_program, exec_tgts.get('MistController'), exec_tgts.get('MistInEBML'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), timeout_program],
         depends: [exec_tgts.get('MistSession')],
         suite: 'EBML', timeout: 300, is_parallel: test_isolation)
    test('MP4 inputs find samples in time linear in the samples they index and read',
         find_program('mp4_page_seek_integration.sh'),
         args: [ffmpeg_program, exec_tgts.get('MistController'), exec_tgts.get('MistInMP4'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'MP4', timeout: 900, is_parallel: false, priority: after_parallel)
    test('VOD HLS pages carry the header times of segments after a timestamp discontinuity',
         find_program('hls_vod_discontinuity_integration.sh'),
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'), exec_tgts.get('MistInHLS'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'HLS', timeout: 600, is_parallel: test_isolation)
    recordingtrackreplacedtest = find_program('recording_track_replaced_integration.sh')
    test('A recording continues across a reconnect that resumes its tracks', recordingtrackreplacedtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'Streams', timeout: 90, is_parallel: test_isolation)
    test('A recording ends cleanly when a reconnect replaces its video track', recordingtrackreplacedtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistUtilNuke'), timeout_program],
         env: {'MIST_REPUBLISH_RESOLUTION': '640x360'},
         suite: 'Streams', timeout: 90, is_parallel: test_isolation)
    liverecordingresumetest = find_program('live_recording_resume_integration.sh')
    test('A scheduled live recording waits for a publisher that resumes', liverecordingresumetest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                exec_tgts.get('MistOutEBML'), exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'Streams', timeout: 120, is_parallel: test_isolation)
    curl_program = find_program('curl', required: false)
    if curl_program.found()
      restreampushtest = find_program('restream_push_integration.sh')
      test('RTMP restream source selection and bounded incompatible-track failure', restreampushtest,
           args: [ffmpeg_program, ffprobe_program, curl_program, exec_tgts.get('MistController'),
                  exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                  exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'), timeout_program],
           suite: 'Streams', timeout: 90, is_parallel: test_isolation)
      pushrewritetest = find_program('http_push_rewrite_integration.sh')
      test('A Matroska PUT renamed by PUSH_REWRITE is admitted once and answered 200', pushrewritetest,
           args: [ffmpeg_program, curl_program, exec_tgts.get('MistController'),
                  exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistOutEBML'), exec_tgts.get('MistUtilNuke')],
           depends: exec_tgts.get('MistInBuffer'), suite: 'EBML', timeout: 60, is_parallel: test_isolation)
    endif
    if curl_program.found() and exec_tgts.has_key('MistOutWebRTC')
      webrtcwhipsetuptest = find_program('webrtc_whip_setup_integration.sh')
      test('WHIP offers get an answer or a logged refusal, and a passive offerer can publish', webrtcwhipsetuptest,
           args: [ffmpeg_program, curl_program, exec_tgts.get('MistController'),
                  exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistOutWebRTC'),
                  exec_tgts.get('MistUtilNuke'), timeout_program],
           depends: exec_tgts.get('MistInBuffer'), suite: 'WebRTC', timeout: 90, is_parallel: test_isolation)
    endif
    livepeerstub = executable('livepeerbroadcasterstub', 'livepeer_broadcaster_stub.cpp')
    livepeervodtest = find_program('livepeer_vod_integration.sh')
    test('Livepeer VOD processing drains its recorded tail', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    test('A rejected VOD Livepeer segment is not sent to its broadcaster again', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_STUB_REJECT_FIRST=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('Livepeer re-posts a segment the gateway has no result for yet', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_STUB_NO_RESULT_FIRST=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A VOD Livepeer segment that misses its budget is sent again and transcoded', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_VOD_LATE_SEGMENT=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('Livepeer VOD drain covers three resend budgets after source EOF', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_VOD_MULTI_BUDGET=1'],
         suite: 'Processing', timeout: 240, is_parallel: test_isolation)
    test('A VOD Livepeer job falls back after consecutive budgets are missed', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_VOD_GATEWAY_DOWN=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('Livepeer upload threads failing on one gateway switch once and drop no segment', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_FAILING_GATEWAY=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A restarted Livepeer process continues a processing stream after what it produced', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_KILL_MIDWAY=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A recording waiting for its header reports a lost buffer when the buffer is killed', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_HEADER_BUFFER_KILLED=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A recording waiting for its header keeps waiting while its buffer is busy in a slow trigger', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_SLOW_REPLACE=1'],
         depends: [exec_tgts.get('MistUtilTrigger')],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A processing recording starts every video track, a late rendition included, with a keyframe', livepeervodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), livepeerstub, timeout_program,
                livepeerprocstateprobe],
         env: ['LIVEPEER_TEST_UNALIGNED_KEYS=1'],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    livepeerlivetest = find_program('livepeer_live_integration.sh')
    livepeerliveargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                        exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                        exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistOutEBML'),
                        exec_tgts.get('MistUtilNuke'), livepeerstub]
    test('Live Livepeer keeps running through a long gateway stall', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'backpressure'},
         suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    test('A stopped Livepeer process exits without waiting for stalled uploads', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'stop-stall'},
         suite: 'Processing', timeout: 120, is_parallel: false, priority: after_parallel)
    test('A killed live Livepeer process is restarted on the next buffer tick', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'restart'},
         suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
    test('A killed live Livepeer process continues its rendition track', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'kill-resume'},
         suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    test('A live Livepeer restart in another resolution replaces its rendition explicitly', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'resolution'},
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A stalled and killed live Livepeer process continues its rendition track', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'stall-kill'},
         suite: 'Processing', timeout: 210, is_parallel: test_isolation)
    test('A live stream whose publisher left stops without restarting its processes', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'live-end'},
         suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    test('A resumable live stream restarts its processes only for a returning publisher', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'live-end-resume'},
         suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    test('A republished live stream\'s Livepeer process with a new job token continues its rendition', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'republish'},
         suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    test('A live Livepeer segment that misses its budget is skipped without stopping the process', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'late-segment'},
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A live Livepeer segment with a slow upload is re-posted within the budget that starts after it', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'slow-upload'},
         suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
    test('A live Livepeer process falls back after consecutive segments miss their budget', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'gateway-down'},
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    test('A live Livepeer session warm-up lets the first segment absorb a slow session setup', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'session-setup'},
         suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
    test('Without a session warm-up the first live Livepeer segment absorbs a slow session setup in its setup allowance', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'session-setup-no-warmup'},
         suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
    test('A live Livepeer process whose sessions are stopped exits without being killed', livepeerlivetest,
         args: livepeerliveargs, env: {'MIST_LIVEPEER_LIVE_MODE': 'stop-sessions'},
         suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
    if have_srt and exec_tgts.has_key('MistOutTSSRT')
      test('A live Livepeer process sends an SRT stream from segment 0', livepeerlivetest,
           args: livepeerliveargs,
           env: {'MIST_LIVEPEER_LIVE_MODE': 'srt-first-segment',
                 'MIST_LIVEPEER_TSSRT': exec_tgts.get('MistOutTSSRT').full_path()},
           depends: exec_tgts.get('MistOutTSSRT'),
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    endif
  endif
  if get_option('WITH_AV') and timeout_program.found()
    processrecordingtest = find_program('process_recording_integration.sh')
    test('Process-controlled recordings wait for late output tracks', processrecordingtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcAV'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    test('ProcAV drains its encoded VOD tail on source EOF', processrecordingtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcAV'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         env: {'MIST_PROCESS_EXPECT_EOF': '1', 'MIST_PROCESS_SOURCE_DURATION': '8',
               'MIST_PROCESS_SOURCE_BFRAMES': '2'},
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    test('ProcAV exits cleanly when its source ends while its sink is between frames', processrecordingtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistProcAV'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         env: {'MIST_PROCESS_ONLY': '1', 'MIST_PROCESS_SOURCE_DURATION': '0.04',
               'MIST_PROCESS_SOURCE_BFRAMES': '2'},
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    boundedcuttest = find_program('bounded_cut_integration.sh')
    test('A bounded live cut over a stopped rendition ends without waiting for it', boundedcuttest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistProcAV'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'Streams', timeout: 150, is_parallel: test_isolation)
    if curl_program.found()
      sessionstoptest = find_program('process_session_stop_integration.sh')
      sessionstopargs = [ffmpeg_program, curl_program, exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
                         exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistProcAV'), exec_tgts.get('MistProcThumbs'),
                         exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistUtilNuke'), livepeerstub]
      test('Session-stop fixture removes its thumbnail directory', find_program('python3'),
           args: [files('session_stop_cleanup_integration.py'), sessionstoptest] + sessionstopargs,
           env: {'MIST_SESSION_STOP_MODE': 'stop'},
           depends: [exec_tgts['MistController'], exec_tgts['MistInBuffer'], exec_tgts['MistOutRTMP'], exec_tgts['MistProcAV'], exec_tgts['MistProcThumbs'], exec_tgts['MistProcLivepeer'], exec_tgts['MistUtilNuke'], livepeerstub],
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      test('Live processes whose sessions are stopped report it and are not restarted', sessionstoptest,
           args: sessionstopargs, env: {'MIST_SESSION_STOP_MODE': 'stop'},
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
      test('A publisher returning after its sessions were stopped gets its processes back', sessionstoptest,
           args: sessionstopargs, env: {'MIST_SESSION_STOP_MODE': 'stop-return'},
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
      test('A Livepeer process whose input session is stopped reports a stop, not a failure', sessionstoptest,
           args: sessionstopargs, env: {'MIST_SESSION_STOP_MODE': 'stop-sink'},
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
      test('A live process whose session ended while it stalled is started again', sessionstoptest,
           args: sessionstopargs, env: {'MIST_SESSION_STOP_MODE': 'expire'},
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
      test('Live processes at the end of their stream report a clean end and are not restarted', sessionstoptest,
           args: sessionstopargs, env: {'MIST_SESSION_STOP_MODE': 'live-end'},
           suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    endif
    processresumetest = find_program('process_resume_integration.sh')
    test('Restarted live processes continue their own output tracks', processresumetest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistProcAV'), exec_tgts.get('MistProcThumbs'),
                exec_tgts.get('MistUtilNuke')],
         suite: 'Processing', timeout: 150, is_parallel: test_isolation)
    processavrepublishtest = find_program('process_av_republish_integration.sh')
    test('Audio ProcAV survives a live republish that replaces track 0', processavrepublishtest,
         args: [ffmpeg_program, exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'),
                exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistProcAV'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    python_program = find_program('python3', required: false)
    if python_program.found()
      processingholdtest = find_program('processing_hold_integration.sh')
      processingholdargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                            exec_tgts.get('MistInMP4'), exec_tgts.get('MistInBuffer'),
                            exec_tgts.get('MistProcThumbs'), exec_tgts.get('MistOutEBML'),
                            exec_tgts.get('MistUtilNuke'), timeout_program, python_program]
      test('Processing recordings keep the whole source through a slow sink', processingholdtest,
           args: processingholdargs, suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('A processing recording keeps the whole source while its sink stalls past the session timeout',
           processingholdtest, args: processingholdargs, env: {'MIST_HOLD_SINK_STALL': '20'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('A processing recording with Thumbs tracks completes through feed pauses longer than a data wait',
           processingholdtest, args: processingholdargs,
           env: {'MIST_HOLD_RECORD_THUMBS': '1', 'MIST_HOLD_SOURCE_DURATION': '120', 'MIST_HOLD_SINK_SPEED': '0.6',
                 'MIST_HOLD_SINK_WAIT': '0'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('A processing feed paused with a 10 s buffer window resumes for a recorder waiting on lookahead',
           processingholdtest, args: processingholdargs,
           env: {'MIST_HOLD_BUFFER_MS': '10000', 'MIST_HOLD_SOURCE_DURATION': '60'},
           suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      processingpushholdtest = find_program('processing_push_hold_integration.sh')
      processingpushholdargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                                exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutRTMP'),
                                exec_tgts.get('MistProcThumbs'), exec_tgts.get('MistOutEBML'),
                                exec_tgts.get('MistUtilNuke'), timeout_program, python_program]
      test('An RTMP push into a processing stream waits for a slow recording', processingpushholdtest,
           args: processingpushholdargs, env: {'MIST_PUSH_HOLD_MODE': 'held'},
           suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      test('An RTMP push that ends during a feed pause keeps the tail it left unread', processingpushholdtest,
           args: processingpushholdargs, env: {'MIST_PUSH_HOLD_MODE': 'tail'},
           suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      test('An RTMP push into a processing stream that nothing holds goes at its own pace', processingpushholdtest,
           args: processingpushholdargs, env: {'MIST_PUSH_HOLD_MODE': 'unheld'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      processingdtscpushholdtest = find_program('processing_dtsc_push_hold_integration.sh')
      processingdtscpushholdargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                                    exec_tgts.get('MistInMP4'), exec_tgts.get('MistInBuffer'),
                                    exec_tgts.get('MistOutDTSC'), exec_tgts.get('MistProcThumbs'),
                                    exec_tgts.get('MistOutEBML'), exec_tgts.get('MistUtilNuke'), timeout_program,
                                    python_program]
      test('A DTSC push that ends during a feed pause keeps the tail it left unread', processingdtscpushholdtest,
           args: processingdtscpushholdargs, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      test('A synchronous DTSC push that ends during a feed pause keeps the tail it left unread',
           processingdtscpushholdtest, args: processingdtscpushholdargs, env: {'MIST_DTSC_PUSH_SYNC': '1'},
           suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      test('A DTSC push of small frames stops at the feed hold, not at the end of its last read',
           processingdtscpushholdtest, args: processingdtscpushholdargs,
           env: {'MIST_DTSC_PUSH_SMALL_FRAMES': '1'}, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      processingpipeholdtest = find_program('processing_pipe_hold_integration.sh')
      processingpipeholdargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                                exec_tgts.get('MistInTS'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInH264'),
                                exec_tgts.get('MistInBuffer'),
                                exec_tgts.get('MistProcThumbs'), exec_tgts.get('MistOutEBML'),
                                exec_tgts.get('MistUtilNuke'), timeout_program, python_program, metakeepawayprobe]
      test('A ts-exec source into a processing stream waits for a slow recording', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'ts'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      if is_variable('resolverunavailable_preload')
        # Where the resolver does not answer, nothing that starts the stream may wait for it: the
        # source runs at its own pace until the recording holds it.
        test('A ts-exec source into a processing stream waits for a slow recording where name lookups fail',
             processingpipeholdtest, args: processingpipeholdargs,
             env: {'MIST_PIPE_HOLD_MODE': 'ts', 'LD_PRELOAD': resolverunavailable_preload.full_path(),
                   'MIST_TEST_RESOLVER_LOG': meson.current_build_dir() / 'pipe-hold-lookups.txt'},
             depends: [exec_tgts.get('MistSession'), resolverunavailable_preload],
             suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      endif
      test('An mkv-exec source into a processing stream waits for a slow recording', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'mkv'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('An HTTP TS pull into a processing stream waits for a slow recording as long as its server waits', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'http-ts'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('An HTTP MKV pull into a processing stream waits for a slow recording as long as its server waits', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'http-mkv'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('A ts-exec source into a processing stream that nothing holds goes at its own pace', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'unheld'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('An HTTP pull of live MKV feeds a buffer', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'http-mkv-unheld'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('Thumbs tracks of a ts-exec source that goes silent for 25 s do not count the silence as their jitter',
           processingpipeholdtest, args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'ts-silent'},
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      test('Thumbs goes on to the end of a ts-exec source in a processing stream that goes silent for 25 s',
           processingpipeholdtest, args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'ts-silent-processing'},
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      test('An h264-exec source into a processing stream waits for a slow recording and ends with every frame',
           processingpipeholdtest, args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'h264'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('An h264-exec source that nothing holds ends at the end of its source', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'h264-unheld'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('A new start of a processing stream right after its source ended replaces the buffer nothing reads',
           processingpipeholdtest, args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'restart'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('A ts-exec source held by a feed pause stops when its buffer is killed', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'ts-buffer-killed'},
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      test('An mkv-exec source held by a feed pause stops when its buffer is killed', processingpipeholdtest,
           args: processingpipeholdargs, env: {'MIST_PIPE_HOLD_MODE': 'mkv-buffer-killed'},
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      processingdraintest = find_program('processing_drain_integration.sh')
      processingdrainargs = [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                             exec_tgts.get('MistInMP4'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                             exec_tgts.get('MistProcThumbs'), exec_tgts.get('MistOutEBML'),
                             exec_tgts.get('MistUtilNuke'), timeout_program, python_program]
      test('Processing recordings write their header at source EOF despite an empty original', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'empty-original'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('Processing buffers stay up while a slow recorder drains after source EOF', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'slow-sink'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('Processing recordings stuck past the stale window report a lost buffer', find_program('python3'),
           args: [files('processing_drain_isolation.py'), processingdraintest] + processingdrainargs,
           env: {'MIST_DRAIN_MODE': 'stuck-sink'},
           suite: 'Processing', timeout: 420, is_parallel: test_isolation)
      test('Processing recordings whose buffer stops mid-drain report a lost buffer', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'buffer-killed'},
           suite: 'Processing', timeout: 300, is_parallel: test_isolation)
      processingslowargs = processingdrainargs + [exec_tgts.get('MistProcLivepeer'), livepeerstub,
                                                  exec_tgts.get('MistProcAV')]
      test('A processing feed waits for a Livepeer producer at 0.05x and the recording holds every track',
           processingdraintest, args: processingslowargs, env: {'MIST_DRAIN_MODE': 'slow-producer'},
           suite: 'Processing', timeout: 2700, is_parallel: test_isolation, priority: 10)
      test('A processing feed waits for ProcAV rungs slower than real time and the recording holds every track',
           processingdraintest, args: processingslowargs, env: {'MIST_DRAIN_MODE': 'slow-rungs'},
           suite: 'Processing', timeout: 2400, is_parallel: test_isolation)
      test('Processing recordings of a very short source keep audio that starts after video', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'late-audio'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('Processing recordings keep a one-frame source video track', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'one-frame'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
      test('Processing recordings started after the buffer drains read that buffer', processingdraintest,
           args: processingdrainargs, env: {'MIST_DRAIN_MODE': 'after-drain'},
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    endif
    thumbnailvodtest = find_program('thumbnail_vod_integration.sh')
    test('Thumbnail VOD publishes JPEG, VTT, trigger, and HTTP artifacts', thumbnailvodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistProcThumbs'),
                exec_tgts.get('MistOutThumbVTT'), exec_tgts.get('MistUtilNuke'),
                timeout_program, files('capture_trigger.sh')],
         suite: 'Processing', timeout: 45, is_parallel: test_isolation)
    test('Thumbnail AV1 VOD publishes complete artifacts', thumbnailvodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistProcThumbs'),
                exec_tgts.get('MistOutThumbVTT'), exec_tgts.get('MistUtilNuke'),
                timeout_program, files('capture_trigger.sh')],
         env: {'MIST_THUMBNAIL_SOURCE_CODEC': 'AV1'},
         suite: 'Processing', timeout: 45, is_parallel: test_isolation)
    test('Thumbnail JPEG VOD publishes complete artifacts', thumbnailvodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistProcThumbs'),
                exec_tgts.get('MistOutThumbVTT'), exec_tgts.get('MistUtilNuke'),
                timeout_program, files('capture_trigger.sh')],
         env: {'MIST_THUMBNAIL_SOURCE_CODEC': 'JPEG'},
         suite: 'Processing', timeout: 45, is_parallel: test_isolation)
    test('A processed VOD longer than its buffer window gets a sprite from its start to its end', thumbnailvodtest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInMP4'), exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistProcThumbs'),
                exec_tgts.get('MistOutThumbVTT'), exec_tgts.get('MistUtilNuke'),
                timeout_program, files('capture_trigger.sh')],
         env: {'MIST_THUMBNAIL_SOURCE_DURATION': '120'},
         suite: 'Processing', timeout: 240, is_parallel: test_isolation)
    test('Recording clock accepts millisecond VFR and rejects duplicate timestamps', find_program('python3'),
         args: [files('recording_clock_integration.py'), ffmpeg_program, ffprobe_program],
         suite: 'JPEGReceiver', timeout: 45, is_parallel: test_isolation)
    jpegreceivertest = find_program('jpeg_receiver_integration.sh')
    test('JPEGReceiver transcodes complete real-time frame sequences', jpegreceivertest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistOutJPEGReceiver'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         suite: 'JPEGReceiver', timeout: 45, is_parallel: test_isolation)
    test('JPEGReceiver accepts 422 JPEG camera frames', jpegreceivertest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistOutJPEGReceiver'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistUtilNuke'), timeout_program],
         env: {'MIST_JPEG_PIXEL_FORMAT': 'yuvj422p'},
         suite: 'JPEGReceiver', timeout: 45, is_parallel: test_isolation)
    rawgeneratortest = find_program('raw_generator_integration.sh')
    test('RawGenerator publishes its advertised raw video stream', rawgeneratortest,
         args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                exec_tgts.get('MistInRawGenerator'), exec_tgts.get('MistOutEBML'),
                exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'), exec_tgts.get('MistUtilNuke')],
         suite: 'RawGenerator', timeout: 45, is_parallel: false, priority: after_parallel)
    if have_onnx
      procstateprobe = executable('procstateprobe', 'proc_state_probe.cpp', header_tgts,
                                  dependencies: libmist_dep)
      onnxrecordingtest = find_program('onnx_vod_recording_integration.sh')
      test('ONNX VOD processing drains its recorded output', onnxrecordingtest,
           args: [ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                  exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'),
                  exec_tgts.get('MistProcAV'), exec_tgts.get('MistProcONNX'),
                  exec_tgts.get('MistOutEBML'), exec_tgts.get('MistSession'),
                  exec_tgts.get('MistUtilLog'), exec_tgts.get('MistUtilNuke'),
                  exec_tgts.get('MistAnalyserEBML'), procstateprobe],
           suite: 'Processing', timeout: 180, is_parallel: test_isolation)
      perl_program = find_program('perl', required: false)
      if perl_program.found()
        streamfeedprobe = executable('streamfeedprobe', 'stream_feed_probe.cpp', header_tgts, dependencies: libmist_dep)
        processinggraphtest = find_program('processing_graph_integration.sh')
        foreach mode : [['av-latency', 'An AV process starts reading at most 1s after its input'],
                        ['slow-onnx', 'A slow ONNX start and a slow recording sink keep the complete source and results'],
                        ['kill-onnx', 'A killed ONNX process neither pauses the feed nor loses its results track']]
          test(mode[1], processinggraphtest,
               args: [mode[0], ffmpeg_program, ffprobe_program, exec_tgts.get('MistController'),
                      exec_tgts.get('MistInEBML'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistProcAV'),
                      exec_tgts.get('MistProcONNX'), exec_tgts.get('MistOutEBML'), exec_tgts.get('MistSession'),
                      exec_tgts.get('MistUtilNuke'), exec_tgts.get('MistAnalyserEBML'), perl_program,
                      streamfeedprobe],
               suite: 'Processing', timeout: 180, is_parallel: test_isolation and mode[0] != 'av-latency',
               priority: mode[0] == 'av-latency' ? after_parallel : 0)
        endforeach
      endif
    endif
  endif
endif

trustedproxytest = executable('trustedproxytest', 'trusted_proxy_unit.cpp', header_tgts,
                              dependencies: libmist_dep)
test('Trusted proxy shared-memory replacement', trustedproxytest, suite: 'HTTP')

h264annexbtest = executable('h264annexbtest', 'h264_annexb_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Annex B initialization conversion', h264annexbtest, suite: 'H264')

triggerstest = executable('triggerstest', 'triggers_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Typed trigger actions and empty stream names', triggerstest, suite: 'Triggers')

triggerhttpintegrationtest = executable('triggerhttpintegrationtest', 'trigger_http_integration.cpp', header_tgts,
                                        dependencies: libmist_dep)
test('HTTP triggers preserve typed actions and failure policy', triggerhttpintegrationtest,
     suite: 'Triggers', timeout: 30)

sessionenvspawntest = executable('sessionenvspawntest', 'session_env_spawn_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('Concurrent session boots and triggers keep every child environment its own', sessionenvspawntest,
     suite: ['Procs', 'Triggers'], timeout: 180, is_parallel: test_isolation)

sessionstartfailuretest = executable('sessionstartfailuretest', 'session_start_failure_unit.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('A session that cannot start is reported at once and stops only viewers', sessionstartfailuretest,
     suite: ['Procs', 'Streams'], timeout: 120)

stopwaittest = executable('stopwaittest', 'stop_wait_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A process told to stop gives up its waits', stopwaittest, suite: ['Procs', 'Streams', 'DTSC'], timeout: 90)

sharedpageopentest = executable('sharedpageopentest', 'shared_page_open_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A page opened before its creator sized it is waited for', sharedpageopentest, suite: 'Runtime')

triggerconfigpolicytest = executable('triggerconfigpolicytest', 'trigger_config_policy_unit.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('Controller validates typed trigger failure policy', triggerconfigpolicytest, suite: 'Triggers')

forktriggercapabilitiestest = executable('forktriggercapabilitiestest', 'fork_trigger_capabilities_unit.cpp',
                                         header_tgts, dependencies: libmist_dep)
test('Fork trigger capabilities match runtime contracts', forktriggercapabilitiestest, suite: 'Triggers')

userneworigintest = executable('userneworigintest', 'user_new_origin_unit.cpp', header_tgts, dependencies: libmist_dep)
test('USER_NEW carries viewer origin and binds sessions to it', userneworigintest, suite: 'Triggers')

playrewritepayloadtest = executable('playrewritepayloadtest', 'play_rewrite_payload_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('PLAY_REWRITE appends the viewer origin, referer, session token and User-Agent', playrewritepayloadtest, suite: 'Triggers')

uuidtest = executable('uuidtest', 'uuid_unit.cpp', header_tgts, dependencies: libmist_dep)
test('UUID generation format and entropy bounds', uuidtest, suite: 'Util')

procstatstest = executable('procstatstest', 'proc_stats_unit.cpp', header_tgts, dependencies: libmist_dep)
test('ProcState contract snapshots and node pressure verdicts', procstatstest, suite: 'Processing')

runtimestatstest = executable('runtimestatstest', 'runtime_stats_unit.cpp')
test('Platform load and Linux PSI accounting', runtimestatstest, suite: 'Processing')

processstreamstatetest = executable('processstreamstatetest', 'process_stream_state_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('Process stream-state diagnostics layout', processstreamstatetest, suite: 'Processing')

onnxprocstatetest = executable('onnxprocstatetest', 'onnx_proc_state_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('ONNX processing pressure and capacity contract', onnxprocstatetest, suite: 'Processing')

sourcemasktest = executable('sourcemasktest', 'source_mask_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A source mask hides a source track from every consumer it leaves out', sourcemasktest, suite: 'Processing')
test('Every process applies source_mask through the shared helper', find_program('python3'),
     args: [files('source_mask_processes.py')], suite: 'Processing')

onnxlifecycletest = executable('onnxlifecycletest', 'onnx_lifecycle_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('ONNX processing output drain lifecycle', onnxlifecycletest, suite: 'Processing')

processinglifecycletest = executable('processinglifecycletest', 'processing_lifecycle_unit.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('Process-controlled producer EOF and output drain policy', processinglifecycletest, suite: 'Processing')

processavbitratetest = executable('processavbitratetest', 'process_av_bitrate_unit.cpp')
test('ProcAV audio bitrate defaults and Opus limits', processavbitratetest, suite: 'Processing')

processavprogresstest = executable('processavprogresstest', 'process_av_progress_unit.cpp')
test('ProcAV bills media advancement independently of its timeline origin', processavprogresstest, suite: 'Processing')

thumbscachetest = executable('thumbscachetest', 'thumbs_cache_unit.cpp')
test('Thumbnail cache keeps a finite source whole and evenly thinned, a live one to its window', thumbscachetest,
     suite: 'Processing')

processsupervisortest = executable('processsupervisortest', 'process_supervisor_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('Process supervisor exit and restart contract', processsupervisortest, suite: 'Processing')

readerkeepalivetest = executable('readerkeepalivetest', 'reader_keepalive_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('A process reader waiting on its process keeps its session alive', readerkeepalivetest, suite: 'Processing')

dropdiagnosticstest = executable('dropdiagnosticstest', 'drop_diagnostics_unit.cpp')
test('Packet and segment drop diagnostic policy', dropdiagnosticstest, suite: 'Processing')

lookaheadwaitdiagnosticstest = executable('lookaheadwaitdiagnosticstest', 'lookahead_wait_diagnostics_unit.cpp')
test('Output lookahead wait diagnostic policy', lookaheadwaitdiagnosticstest, suite: 'Processing')

offlinestreamstatetest = executable('offlinestreamstatetest', 'offline_stream_state_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('Offline stream state preserves the diagnostics ABI', offlinestreamstatetest, suite: 'Streams')

sortedpageinfotest = executable('sortedpageinfotest', 'sorted_page_info_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Buffered packets start out with every field cleared', sortedpageinfotest, suite: 'Streams')

streamstatepagetest = executable('streamstatepagetest', 'stream_state_page_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('A stream state page stays mapped between reads and follows its inputs', streamstatepagetest, suite: 'Streams')
streamtagstest = executable('streamtagstest', 'stream_tags_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A tag-filtered trigger fires when the stream tags cannot be read', streamtagstest, suite: 'Streams',
     is_parallel: test_isolation)

semaphoretimedwaittest = executable('semaphoretimedwaittest', 'semaphore_timed_wait_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('Timed semaphore waits wait as long as asked and count what they acquire', semaphoretimedwaittest,
     suite: 'Streams', timeout: 30)

outputstartpolicytest = executable('outputstartpolicytest', 'output_start_policy_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('Output startup routes offline and rewrite states once', outputstartpolicytest, suite: 'Streams')

connectorhandovertest = executable('connectorhandovertest', 'connector_handover_unit.cpp', header_tgts,
                                   dependencies: libmist_dep)
test('Replaced connectors wait for the previous listener to release its port', connectorhandovertest,
     suite: 'Controller')

  connectorhandoverintegration = find_program('connector_handover_integration.sh')
  test('An idle HTTP listener releases its port when its settings change', connectorhandoverintegration,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
       suite: 'Controller', timeout: 60, is_parallel: test_isolation)
  statuscurl = find_program('curl', required: false)
  if statuscurl.found()
    statusplayrewritetest = find_program('http_status_play_rewrite_integration.sh')
    test('Stream info requests send the viewer origin, referer, token and User-Agent to PLAY_REWRITE', statusplayrewritetest,
         args: [statuscurl, exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
         suite: 'Triggers', timeout: 60, is_parallel: test_isolation)
  endif
  controllerenvaccounttest = find_program('controller_env_account_integration.sh')
  test('The API account from the environment is stored and never reaches child processes', controllerenvaccounttest,
       args: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP')],
       suite: 'Controller', timeout: 60, is_parallel: test_isolation)
  informationalflagstest = find_program('informational_flags_integration.sh')
  test('Every binary prints its version as one process and exits, under any name', informationalflagstest,
       args: [exec_tgts.get('MistController')], depends: exec_tgts.values(),
       env: {'MIST_INFORMATIONAL_ASAN': get_option('b_sanitize').contains('address') ? '1' : '0'},
       suite: 'Controller', timeout: 120, is_parallel: test_isolation)
  controllerangeltest = find_program('controller_angel_integration.sh')
  test('The controller angel runs one controller under any name', controllerangeltest,
       args: [exec_tgts.get('MistController')],
       suite: 'Controller', timeout: 60, is_parallel: test_isolation)
  controllerstatssegmentstest = find_program('controller_stats_segments_integration.sh')
  test('A controller beside a previous release\'s pages keeps its sessions and its own layout',
       controllerstatssegmentstest, args: [exec_tgts.get('MistController'), commsstatssegmentstest],
       suite: 'Controller', timeout: 90, is_parallel: test_isolation)

bufferholdtest = executable('bufferholdtest', 'buffer_hold_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Processing recorders pin the buffer and pace the feed', bufferholdtest, suite: 'Processing')

segmentclocktest = executable('segmentclocktest', 'segment_clock_unit.cpp', header_tgts)
test('Recording segments never start before the previous one ended', segmentclocktest, suite: 'Processing')

recordingsummarytest = executable('recordingsummarytest', 'recording_summary_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Recording summary names the source of derived tracks', recordingsummarytest, suite: 'Processing')

offlineattempttest = executable('offlineattempttest', 'offline_attempt_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('Offline input attempts isolate nested result channels', offlineattempttest, suite: 'Streams')

controllerstatisticspolicytest = executable('controllerstatisticspolicytest',
                                            'controller_statistics_policy_unit.cpp', header_tgts,
                                            dependencies: libmist_dep)
test('Controller statistics preserve collection semantics', controllerstatisticspolicytest,
     suite: 'Controller')

inputbalancerpolicytest = executable('inputbalancerpolicytest', 'input_balancer_policy_unit.cpp', header_tgts,
                                     dependencies: libmist_dep)
test('Balancer distinguishes offline sources from fallback failures', inputbalancerpolicytest,
     suite: 'Inputs')

inputbufferlifecycletest = executable('inputbufferlifecycletest',
                                      files('input_buffer_lifecycle_unit.cpp', '../src/input/input.cpp',
                                            '../src/input/input_buffer.cpp', '../src/io.cpp'),
                                      header_tgts,
                                      dependencies: libmist_dep)
test('Input buffer producer EOF lifecycle', inputbufferlifecycletest, suite: 'Processing')

bufferpausetest = executable('bufferpausetest', 'buffer_pause_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A buffer leaves out a limited time in which it did not run', bufferpausetest, suite: 'Processing')

if host_machine.system() != 'windows'
  sharedpageunavailabletest = executable('sharedpageunavailabletest', 'shared_page_unavailable_unit.cpp', header_tgts,
                                         dependencies: libmist_dep)
  test('A shared page that cannot be created does not crash its writer', sharedpageunavailabletest)
  test('The controller does not start without a trigger page', find_program('python3'),
       args: [files('required_page_integration.py'), exec_tgts.get('MistController')],
       suite: 'Controller', timeout: 120, is_parallel: test_isolation)
  triggerpageprobe = executable('triggerpageprobe', 'trigger_page_probe.cpp', header_tgts, dependencies: libmist_dep)
  foreach name, mode : {
    'Changing the triggers never hides a configured trigger': 'update',
    'A rolling restart never hides a configured trigger': 'restart',
    'A new controller removes the triggers that are no longer configured': 'leftover',
  }
    test(name, find_program('python3'),
         args: [files('trigger_page_update_integration.py'), mode, exec_tgts.get('MistController'), triggerpageprobe],
         suite: 'Controller', timeout: 180, is_parallel: test_isolation)
  endforeach
  streampageprobe = executable('streampageprobe', 'stream_page_probe.cpp', header_tgts, dependencies: libmist_dep)
  foreach name, mode : {
    'Changing a stream never hides its configuration': 'update',
    'A rolling restart never hides a stream configuration': 'restart',
    'A new controller removes the pages of streams that are no longer configured': 'leftover',
    'A stream page that cannot be replaced is written later': 'retry',
    'A stream page stays in use while its new page cannot be written for a moment': 'blocked',
    'An outdated stream page is removed when its new page stays impossible to write': 'withdrawn',
  }
    test(name, find_program('python3'),
         args: [files('stream_page_update_integration.py'), mode, exec_tgts.get('MistController'), streampageprobe],
         suite: 'Controller', timeout: 180, is_parallel: test_isolation)
  endforeach
  foreach name, mode : {
    'The controller API needs a login from every client': 'account',
    'Only a JSON POST creates the first API account': 'no-account',
  }
    test(name, find_program('python3'),
         args: [files('controller_access_integration.py'), mode, exec_tgts.get('MistController')],
         suite: 'Controller', timeout: 90, is_parallel: test_isolation)
  endforeach
  foreach name, mode : {
    'The UDP API takes stream tags only from Mist\'s own processes': 'tokens',
    'The UDP API does not open on a routed address without local trust': 'bind',
  }
    test(name, find_program('python3'),
         args: [files('udp_api_process_token_integration.py'), mode, exec_tgts.get('MistController')],
         depends: [exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
         suite: 'API', timeout: 120, is_parallel: test_isolation)
  endforeach
  foreach name, mode : {
    'Two GET requests in one write are both answered': 'pipelined',
    'A GET with a body in a second packet is answered': 'body',
  }
    test(name, find_program('python3'),
         args: [files('http_request_length_integration.py'), mode, exec_tgts.get('MistController')],
         depends: [exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
         suite: 'HTTP', timeout: 90, is_parallel: test_isolation)
  endforeach
  test('The player page shows request data as data', find_program('python3'),
       args: [files('http_player_page_escaping_integration.py'), exec_tgts.get('MistController')],
       depends: [exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
       suite: 'HTTP', timeout: 90, is_parallel: test_isolation)
  test('The API WebSocket cannot create the first account', find_program('python3'),
       args: [files('controller_websocket_account_integration.py'), exec_tgts.get('MistController')],
       suite: 'Controller', timeout: 90, is_parallel: test_isolation)
  if exec_tgts.has_key('MistOutDTSC')
    test('Non-DTSC bytes on the DTSC port are logged once with the peer address, not as a failure',
         find_program('python3'),
         args: [files('dtsc_invalid_peer_integration.py'), exec_tgts.get('MistController')],
         depends: [exec_tgts.get('MistOutDTSC'), exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistUtilNuke')],
         suite: 'DTSC', timeout: 90, is_parallel: test_isolation)
  endif
  foreach mode : ['default', 'by-hand', 'switch']
    test('Device discovery is opt-in and serves cameras added by hand: ' + mode, find_program('python3'),
         args: [files('device_discovery_opt_in_integration.py'), meson.project_build_root(), mode],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP')],
         suite: 'Device', timeout: 120, is_parallel: test_isolation)
  endforeach
  if exec_tgts.has_key('MistInDTSC')
    test('A DTSC source that sends no DTSC packet ends the input at once', find_program('python3'),
         args: [files('dtsc_input_invalid_header_integration.py'), meson.project_build_root()],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInDTSC'), exec_tgts.get('MistInBuffer'),
                   exec_tgts.get('MistOutHTTP'),
                   exec_tgts.get('MistUtilNuke')],
         suite: 'DTSC', timeout: 120, is_parallel: test_isolation)
  endif
  if exec_tgts.has_key('MistOutHTTPS') and find_program('openssl', required: false).found()
    test('MistUtilCertbot installs a certificate and its token allows nothing more', find_program('python3'),
         args: [files('certbot_token_integration.py'), meson.project_build_root()],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistUtilCertbot'), exec_tgts.get('MistOutHTTPS'),
                   exec_tgts.get('MistOutHTTP')],
         suite: 'Controller', timeout: 120, is_parallel: test_isolation)
    test('A TLS client that never speaks is dropped', find_program('python3'),
         args: [files('https_handshake_deadline_integration.py'), meson.project_build_root()],
         depends: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTPS'), exec_tgts.get('MistOutHTTP')],
         suite: 'HTTP', timeout: 120, is_parallel: test_isolation)
  endif
  if exec_tgts.has_key('MistOutHTTPS')
    handoverprobe = executable('MistOutHandoverProbe',
                               ['../src/output/mist_out.cpp', '../src/output/output.cpp',
                                '../src/output/output_http.cpp', io_cpp],
                               header_tgts, dependencies: libmist_dep,
                               cpp_args: [string_opt.format('OUTPUTTYPE', '../../test/http_handover_probe.h'),
                                          '-DTS_BASECLASS=Output'])
    foreach name, mode : {
      'A handed over HTTP request arrives whole and stays private': 'http',
      'A handed over HTTPS request arrives whole and stays private': 'https',
      'A handed over request can be larger than a pipe': 'large',
      'A connector that cannot start leaves no request behind': 'failed-start',
      'A connector only reads the file of its own handover': 'descriptor',
      'Only the program that a handover starts gets its file': 'stand-in',
      'Media paths of the controller never reach the API or pass on its login': 'media',
      'A saved empty media token gives no access': 'media-saved',
    }
      test(name, find_program('python3'),
           args: [files('http_handover_integration.py'), mode, meson.project_build_root(), handoverprobe],
           depends: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistOutHTTPS'),
                     exec_tgts.get('MistOutJSON'), exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'),
                     exec_tgts.get('MistUtilLog')],
           suite: 'HTTP', timeout: 180, is_parallel: test_isolation)
    endforeach
    if is_variable('resolverunavailable_preload')
      test('A request the controller hands over has no host name to look up', find_program('python3'),
           args: [files('http_handover_integration.py'), 'media-no-lookup', meson.project_build_root(), handoverprobe],
           env: {'LD_PRELOAD': resolverunavailable_preload.full_path(),
                 'MIST_TEST_RESOLVER_LOG': meson.current_build_dir() / 'handover-lookups.txt'},
           depends: [exec_tgts.get('MistController'), exec_tgts.get('MistOutHTTP'), exec_tgts.get('MistOutHTTPS'),
                     exec_tgts.get('MistOutJSON'), exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'),
                     exec_tgts.get('MistUtilLog'), resolverunavailable_preload],
           suite: 'HTTP', timeout: 300, is_parallel: test_isolation)
    endif
  endif
  sessionvaluesprobe = executable('sessionvaluesprobe', 'session_values_probe.cpp', header_tgts,
                                  dependencies: libmist_dep)
  test('The values of a viewer reach only its own session, unchanged', find_program('python3'),
       args: [files('session_values_integration.py'), 'values', meson.project_build_root(), sessionvaluesprobe],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'),
                 exec_tgts.get('MistUtilLog')],
       suite: 'Comms', timeout: 300, is_parallel: test_isolation)
  test('A viewer arriving during idle session teardown gets a new admission decision', find_program('python3'),
       args: [files('session_values_integration.py'), 'idle', meson.project_build_root(), sessionvaluesprobe],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistSession'), exec_tgts.get('MistUtilNuke'),
                 exec_tgts.get('MistUtilLog')],
       suite: 'Comms', timeout: 90, is_parallel: test_isolation)
  if exec_tgts.has_key('MistUtilSandbox')
    foreach name, mode : {
      'The sandbox helper confines reads, writes, the network and inherited descriptors': 'helper',
      'Hardware device nodes stay usable in the sandbox of configured commands': 'devices',
      'Configured commands run in their sandbox, which only refuses them when it is required': 'mist',
      'With the network off the sandbox also refuses MPTCP sockets': 'mptcp',
      'With the network off the sandbox also refuses io_uring': 'io_uring',
      'The sandbox acts on kernels without Landlock or with older Landlock as its policy says': 'abi',
    }
      test(name, find_program('python3'),
           args: [files('configured_sandbox_integration.py'), mode, meson.project_build_root()],
           depends: [exec_tgts.get('MistUtilSandbox'), exec_tgts.get('MistController'), exec_tgts.get('MistInTS')],
           suite: 'Controller', timeout: 120, is_parallel: test_isolation)
    endforeach
    sandboxthreadstest = executable('sandboxthreadstest', 'sandbox_threads_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
    test('Many threads start configured commands through their sandbox at once', sandboxthreadstest,
         args: [meson.project_build_root()], depends: [exec_tgts.get('MistUtilSandbox')],
         suite: 'Controller', timeout: 120, is_parallel: test_isolation)
  endif
  test('Only allowed programs run from the configuration', find_program('python3'),
       args: [files('configured_command_integration.py'), meson.project_build_root()],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInTS'), exec_tgts.get('MistInEBML'),
                 exec_tgts.get('MistOutEBML'), exec_tgts.get('MistOutHTTPTS')],
       suite: 'Controller', timeout: 300, is_parallel: test_isolation)
  test('A dying source command shows its exit status and gets no Mist library directories', find_program('python3'),
       args: [files('configured_source_exit_integration.py'), meson.project_build_root()],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInTS'), exec_tgts.get('MistInBuffer'),
                 exec_tgts.get('MistOutHTTP')],
       suite: 'Controller', timeout: 120, is_parallel: test_isolation)
  test('A controller that waits for an input to start still stops', find_program('python3'),
       args: [files('input_start_stop_integration.py'), exec_tgts.get('MistController'), exec_tgts.get('MistInBalancer')],
       depends: [exec_tgts.get('MistUtilNuke')],
       suite: 'Inputs', timeout: 180, is_parallel: test_isolation)
  test('A source from the load balancer is used exactly as it was returned', find_program('python3'),
       args: [files('balancer_literal_source_integration.py'), exec_tgts.get('MistController'),
              exec_tgts.get('MistInBalancer'), exec_tgts.get('MistOutEBML')],
       depends: [exec_tgts.get('MistUtilNuke')],
       suite: 'Inputs', timeout: 180, is_parallel: test_isolation)
endif

inputbufferprocesstest = executable('inputbufferprocesstest',
                                    files('input_buffer_process_unit.cpp', '../src/input/input.cpp',
                                          '../src/input/input_buffer.cpp', '../src/io.cpp'),
                                    header_tgts,
                                    dependencies: libmist_dep)
test('Input buffer source-only inhibitors and PROCESS_REPLACE', inputbufferprocesstest, suite: 'Processing',
     timeout: 60)

if host_machine.system() == 'linux'
  bufferzombietest = executable('bufferzombietest',
                                 files('input_buffer_zombie_unit.cpp', '../src/input/input.cpp',
                                       '../src/input/input_buffer.cpp', '../src/io.cpp'),
                                 header_tgts, dependencies: libmist_dep)
  test('The buffer collects an unreaped producer exit on its supervision pass', bufferzombietest,
       suite: 'Processing')
  exitpublicationtest = executable('exitpublicationtest', 'process_exit_publication_unit.cpp',
                                    header_tgts, dependencies: libmist_dep)
  test('Child liveness waits for the reaper to publish its exit status', exitpublicationtest,
       suite: 'Processes')
endif

controlleralwaysontest = executable('controlleralwaysontest', 'controller_always_on_unit.cpp', header_tgts,
                                    dependencies: libmist_dep)
test('Always-on inputs are adopted, not duplicated, after a rolling restart', controlleralwaysontest,
     suite: 'Controller')
stalelockfixture = executable('stale_lock_fixture', 'stale_lock_fixture.cpp', header_tgts, dependencies: libmist_dep)
alwaysonstalelocktest = find_program('always_on_stale_lock_integration.sh')
test('An always-on input whose dead predecessor left its pull lock taken is started again', alwaysonstalelocktest,
     args: [exec_tgts.get('MistController'), exec_tgts.get('MistInTS'), exec_tgts.get('MistUtilNuke'), stalelockfixture],
     depends: exec_tgts.get('MistInBuffer'), suite: 'Controller', timeout: 90, is_parallel: test_isolation)

if get_option('WITH_AV')
  avcodecregistrytest = executable('avcodecregistrytest', 'av_codec_registry.cpp', header_tgts, dependencies: av_libs)
  test('Pinned FFmpeg codec registry contract', avcodecregistrytest, suite: 'AV')
  avcodecmaptest = executable('avcodecmaptest', 'av_codec_map_unit.cpp', header_tgts, dependencies: av_codec_map_dep)
  test('AV codec mapping and surround channel layouts', avcodecmaptest, suite: 'AV')
  test('AV processors retain their supported codec contracts', find_program('python3'),
       args: [files('av_codec_capabilities.py'), exec_tgts.get('MistProcAV'), exec_tgts.get('MistProcThumbs')], suite: 'AV')

endif


# The only argument is simply the 'alg' parameter value as defined in the JWA spec (RFC7518)
jwttest = executable('jwttest', 'jwt.cpp', header_tgts, dependencies: libmist_dep)
test('No digital signature or MAC performed', jwttest, suite: 'JSON Web Tokens', args: ['none','eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0'])
test('HMAC using SHA-256', jwttest, suite: 'JSON Web Tokens', args: ['HS256','eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.KMUFsIDTnFmyG3nMiGM6H9FNFUROf3wh7SmqJp-QV30','{"kty":"oct","k":"YS1zdHJpbmctc2VjcmV0LWF0LWxlYXN0LTI1Ni1iaXRzLWxvbmc="}'])
test('HMAC using SHA-384', jwttest, suite: 'JSON Web Tokens', args: ['HS384','eyJhbGciOiJIUzM4NCIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.owv7q9nVbW5tqUezF_G2nHTra-ANW3HqW9epyVwh08Y-Z-FKsnG8eBIpC4GTfTVU','{"kty":"oct","k":"YS12YWxpZC1zdHJpbmctc2VjcmV0LXRoYXQtaXMtYXQtbGVhc3QtMzg0LWJpdHMtbG9uZw=="}'])
test('HMAC using SHA-512', jwttest, suite: 'JSON Web Tokens', args: ['HS512','eyJhbGciOiJIUzUxMiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.ANCf_8p1AE4ZQs7QuqGAyyfTEgYrKSjKWkhBk5cIn1_2QVr2jEjmM-1tu7EgnyOf_fAsvdFXva8Sv05iTGzETg','{"kty":"oct","k":"YS12YWxpZC1zdHJpbmctc2VjcmV0LXRoYXQtaXMtYXQtbGVhc3QtNTEyLWJpdHMtbG9uZy13aGljaC1pcy12ZXJ5LWxvbmc="}'])
test('RSASSA-PKCS1-v1_5 using SHA-256', jwttest, suite: 'JSON Web Tokens', args: ['RS256','eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.NHVaYe26MbtOYhSKkoKYdFVomg4i8ZJd8_-RU8VNbftc4TSMb4bXP3l3YlNWACwyXPGffz5aXHc6lty1Y2t4SWRqGteragsVdZufDn5BlnJl9pdR_kdVFUsra2rWKEofkZeIC4yWytE58sMIihvo9H1ScmmVwBcQP6XETqYd0aSHp1gOa9RdUPDvoXQ5oqygTqVtxaDr6wUFKrKItgBMzWIdNZ6y7O9E0DhEPTbE9rfBo6KTFsHAZnMg4k68CDp2woYIaXbmYTWcvbzIuHO7_37GT79XdIwkm95QJ7hYC9RiwrV7mesbY4PAahERJawntho0my942XheVLmGwLMBkQ','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])
test('RSASSA-PKCS1-v1_5 using SHA-384', jwttest, suite: 'JSON Web Tokens', args: ['RS384','eyJhbGciOiJSUzM4NCIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.o1hC1xYbJolSyh0-bOY230w22zEQSk5TiBfc-OCvtpI2JtYlW-23-8B48NpATozzMHn0j3rE0xVUldxShzy0xeJ7vYAccVXu2Gs9rnTVqouc-UZu_wJHkZiKBL67j8_61L6SXswzPAQu4kVDwAefGf5hyYBUM-80vYZwWPEpLI8K4yCBsF6I9N1yQaZAJmkMp_Iw371Menae4Mp4JusvBJS-s6LrmG2QbiZaFaxVJiW8KlUkWyUCns8-qFl5OMeYlgGFsyvvSHvXCzQrsEXqyCdS4tQJd73ayYA4SPtCb9clz76N1zE5WsV4Z0BYrxeb77oA7jJhh994RAPzCG0hmQ','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])
test('RSASSA-PKCS1-v1_5 using SHA-512', jwttest, suite: 'JSON Web Tokens', args: ['RS512','eyJhbGciOiJSUzUxMiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.jYW04zLDHfR1v7xdrW3lCGZrMIsVe0vWCfVkN2DRns2c3MN-mcp_-RE6TN9umSBYoNV-mnb31wFf8iun3fB6aDS6m_OXAiURVEKrPFNGlR38JSHUtsFzqTOj-wFrJZN4RwvZnNGSMvK3wzzUriZqmiNLsG8lktlEn6KA4kYVaM61_NpmPHWAjGExWv7cjHYupcjMSmR8uMTwN5UuAwgW6FRstCJEfoxwb0WKiyoaSlDuIiHZJ0cyGhhEmmAPiCwtPAwGeaL1yZMcp0p82cpTQ5Qb-7CtRov3N4DcOHgWYk6LomPR5j5cCkePAz87duqyzSMpCB0mCOuE3CU2VMtGeQ','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])
test('ECDSA using P-256 and SHA-256', jwttest, suite: 'JSON Web Tokens', args: ['ES256','eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.tyh-VfuzIxCyGYDlkBA7DfyjrqmSHu6pQ2hoZuFqUSLPNY2N0mpHb3nk5K17HWP_3cYHBw7AhHale5wky6-sVA','{"kty":"EC","use":"sig","alg":"ES256","crv":"P-256","x":"EVs_o5-uQbTjL3chynL4wXgUg2R9q9UU8I5mEovUf84","y":"kGe5DgSIycKp8w9aJmoHhB1sB3QTugfnRWm5nU_TzsY"}'])
test('ECDSA using P-384 and SHA-384', jwttest, suite: 'JSON Web Tokens', args: ['ES384','eyJhbGciOiJFUzM4NCIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.VUPWQZuClnkFbaEKCsPy7CZVMh5wxbCSpaAWFLpnTe9J0--PzHNeTFNXCrVHysAa3eFbuzD8_bLSsgTKC8SzHxRVSj5eN86vBPo_1fNfE7SHTYhWowjY4E_wuiC13yoj','{"kty":"EC","use":"sig","alg":"ES384","crv":"P-384","x":"C1uWSXj2czCDwMTLWV5BFmwxdM6PX9p-Pk9Yf9rIf374m5XP1U8q79dBhLSIuaoj","y":"svOT39UUcPJROSD1FqYLued0rXiooIii1D3jaW6pmGVJFhodzC31cy5sfOYotrzF"}'])
test('ECDSA using P-521 and SHA-512', jwttest, suite: 'JSON Web Tokens', args: ['ES512','eyJhbGciOiJFUzUxMiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.AbVUinMiT3J_03je8WTOIl-VdggzvoFgnOsdouAs-DLOtQzau9valrq-S6pETyi9Q18HH-EuwX49Q7m3KC0GuNBJAc9Tksulgsdq8GqwIqZqDKmG7hNmDzaQG1Dpdezn2qzv-otf3ZZe-qNOXUMRImGekfQFIuH_MjD2e8RZyww6lbZk','{"kty":"EC","use":"sig","alg":"ES512","crv":"P-521","x":"AYHOB2c_v3wWwu5ZhMMNADtzSvcFWTw2dFRJ7GlBSxGKU82_dJyE7SVHD1G7zrHWSGdUPH526rgGIMVy-VIBzKMs","y":"AIm-O-jJMsmID5NAV2at5quMyJk0TbmlPbJY_U1Sd0nE9y9W18FbjyQ86a-RjhaWo_lsDAJfBuwqsKCTrFuynXZ7"}'])
test('RSASSA-PSS using SHA-256 and MGF1 with SHA-256', jwttest, suite: 'JSON Web Tokens', args: ['PS256','eyJhbGciOiJQUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.iOeNU4dAFFeBwNj6qdhdvm-IvDQrTa6R22lQVJVuWJxorJfeQww5Nwsra0PjaOYhAMj9jNMO5YLmud8U7iQ5gJK2zYyepeSuXhfSi8yjFZfRiSkelqSkU19I-Ja8aQBDbqXf2SAWA8mHF8VS3F08rgEaLCyv98fLLH4vSvsJGf6ueZSLKDVXz24rZRXGWtYYk_OYYTVgR1cg0BLCsuCvqZvHleImJKiWmtS0-CymMO4MMjCy_FIl6I56NqLE9C87tUVpo1mT-kbg5cHDD8I7MjCW5Iii5dethB4Vid3mZ6emKjVYgXrtkOQ-JyGMh6fnQxEFN1ft33GX2eRHluK9eg','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])
test('RSASSA-PSS using SHA-384 and MGF1 with SHA-384', jwttest, suite: 'JSON Web Tokens', args: ['PS384','eyJhbGciOiJQUzM4NCIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.Lfe_aCQme_gQpUk9-6l9qesu0QYZtfdzfy08w8uqqPH_gnw-IVyQwyGLBHPFBJHMbifdSMxPjJjkCD0laIclhnBhowILu6k66_5Y2z78GHg8YjKocAvB-wSUiBhuV6hXVxE5emSjhfVz2OwiCk2bfk2hziRpkdMvfcITkCx9dmxHU6qcEIsTTHuH020UcGayB1-IoimnjTdCsV1y4CMr_ECDjBrqMdnontkqKRIM1dtmgYFsJM6xm7ewi_ksG_qZHhaoBkxQ9wq9OVQRGiSZYowCp73d2BF3jYMhdmv2JiaUz5jRvv6lVU7Quq6ylVAlSPxeov9voYHO1mgZFCY1kQ','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])
test('RSASSA-PSS using SHA-512 and MGF1 with SHA-512', jwttest, suite: 'JSON Web Tokens', args: ['PS512','eyJhbGciOiJQUzUxMiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkpvaG4gRG9lIiwiYWRtaW4iOnRydWUsImlhdCI6MTUxNjIzOTAyMn0.J5W09-rNx0pt5_HBiydR-vOluS6oD-RpYNa8PVWwMcBDQSXiw6-EPW8iSsalXPspGj3ouQjAnOP_4-zrlUUlvUIt2T79XyNeiKuooyIFvka3Y5NnGiOUBHWvWcWp4RcQFMBrZkHtJM23sB5D7Wxjx0-HFeNk-Y3UJgeJVhg5NaWXypLkC4y0ADrUBfGAxhvGdRdULZivfvzuVtv6AzW6NRuEE6DM9xpoWX_4here-yvLS2YPiBTZ8xbB3axdM99LhES-n52lVkiX5AWg2JJkEROZzLMpaacA_xlbUz_zbIaOaoqk8gB5oO7kI6sZej3QAdGigQy-hXiRnW_L98d4GQ','{"kty":"RSA","n":"u1SU1LfVLPHCozMxH2Mo4lgOEePzNm0tRgeLezV6ffAt0gunVTLw7onLRnrq0_IzW7yWR7QkrmBL7jTKEn5u-qKhbwKfBstIs-bMY2Zkp18gnTxKLxoS2tFczGkPLPgizskuemMghRniWaoLcyehkd3qqGElvW_VDL5AaWTg0nLVkjRo9z-40RQzuVaE8AkAFmxZzow3x-VJYKdjykkJ0iT9wCS0DRTXu269V264Vf_3jvredZiKRkgwlL9xNAwxXFg0x_XFw005UWVRIkdgcKWTjpBP2dPwVZ4WWC-9aGVd-Gyn1o0CLelf4rEjGoXbAAEgAqeGUxrcIlbjXfbcmw","e":"AQAB"}'])


sockbuftest = executable('sockbuftest', 'socketbuffer.cpp', header_tgts, dependencies: libmist_dep)
test('Socket buffer test 8KiB', sockbuftest, args: ['1024'])
test('Socket buffer test 64KiB', sockbuftest, args: ['8192'])
test('Socket buffer test 8MiB', sockbuftest, args: ['1048576'])

socketaddresstest = executable('socketaddresstest', 'socket_address_unit.cpp', header_tgts,
                               dependencies: libmist_dep)
test('Unknown socket address is not an operational failure', socketaddresstest, suite: 'Sockets')

socketsendlimittest = executable('socketsendlimittest', 'socket_send_limit_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Socket bounded writes preserve skipped prefixes and partial sends', socketsendlimittest, suite: 'Sockets')

if usessl
  nativecryptoprobe = executable('nativecryptoprobe', 'native_crypto_probe.cpp', header_tgts,
                                 dependencies: libmist_dep, install: true,
                                 install_dir: get_option('libdir') / 'mistserver')
  test('Native WebRTC runtime authenticates SRTP and SRTCP', nativecryptoprobe,
       suite: ['WebRTC', 'Packaging'])

  tlssetuptest = executable('tlssetuptest', 'tls_setup_unit.cpp', header_tgts,
                            dependencies: libmist_dep)
  test('TLS key logging follows the active setup context', tlssetuptest, suite: 'Sockets')

  dtlsloopbacktest = executable('dtlsloopbacktest', 'dtls_loopback_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
  test('WebRTC DTLS-SRTP loopback handshake', dtlsloopbacktest, suite: ['Sockets', 'WebRTC'],
       timeout: 15)

  webrtcdtlspathtest = executable('webrtcdtlspathtest', 'webrtc_dtls_path_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
  test('WebRTC DTLS association follows the peer across candidate pairs, also mid-handshake', webrtcdtlspathtest,
       suite: 'WebRTC', timeout: 60)
endif

proctest = executable('proctest', 'procs.cpp', header_tgts, dependencies: libmist_dep)
test('Retrieve stdout from child', proctest, suite: 'Procs', args: ['output_capture'])
test('Child moves stdin to stdout ', proctest, suite: 'Procs', args: ['output_loop'])
test('Sleep then retrieve stdout', proctest, suite: 'Procs', args: ['output_delay'])
test('Check ability to kill lingering child processes', proctest, suite: 'Procs', args: ['child_linger'])
test('Check piped process with good/bad file descriptors', proctest, suite: 'Procs', args: ['fds'])

shellsplittest = executable('shellsplittest', 'shellsplit.cpp', header_tgts, dependencies: libmist_dep)
test('Shell argument splitter', shellsplittest, args: ['hi "a banana" "" sauce    pudding "miauw"\'"\' "a"\'\'"z"'], env: {'OUTC':'7', 'OUT1':'hi', 'OUT2':'a banana', 'OUT3':'', 'OUT4':'sauce', 'OUT5':'pudding', 'OUT6':'miauw"', 'OUT7':'az'})

jsoniterremovetest = executable('jsoniterremovetest', 'json_iter_remove_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('Iterator remove visits every remaining element once', jsoniterremovetest, suite: 'JSON parser / printer')

jsontest = executable('jsontest', 'json.cpp', header_tgts, dependencies: libmist_dep)
test('Empty array', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[]', 'JSON_RESULT':'[]'})
test('Empty object', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'{}', 'JSON_RESULT':'{}'})
test('Blank string', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'', 'JSON_RESULT':''})
test('Strange numbers', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[-1,-1.1,{"-1":-1},-1]', 'JSON_RESULT':'[-1,-1.1,{"-1":-1},-1]'})
test('Newline', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'\n', 'JSON_RESULT':''})
test('Carriage return, newline', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'\r\n', 'JSON_RESULT':''})
test('Array with carriage return and newline mixed', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'\r\n[\n1\n,\n2\r\n]', 'JSON_RESULT':'[1,2]'})
test('Large integer', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'123456789000', 'JSON_RESULT':'123456789000'})
test('11 slices of Pi', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'3.1415926536', 'JSON_RESULT':'3.1415926536'})
test('String with unicode', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'"(\u256F\u00B0\u25A1\u00B0\uFF09\u256F\uFE35 \u253B\u2501\u253B"', 'JSON_RESULT':'"(\\u256F\\u00B0\\u25A1\\u00B0\\uFF09\\u256F\\uFE35 \\u253B\\u2501\\u253B"'})
test('Array of various bools and nulls', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[n,n,t,t,f,n,f,n,n]', 'JSON_RESULT':'[null,null,true,true,false,null,false,null,null]'})
test('Unclosed array', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[[]', 'JSON_RESULT':'[[]]'})
test('Invalid symbols', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'-inf', 'JSON_RESULT':'null'})
test('Invalid symbols in array', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[-inf]', 'JSON_RESULT':'[null]'})
test('Complex structure', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'[{"a":[1,2,3.14]},n,[t,f]]', 'JSON_RESULT':'[{"a":[1,2,3.14]},null,[true,false]]'})
test('Empty object member', jsontest, suite: 'JSON parser / printer', env : {'JSON_STRING':'{"test":}', 'JSON_RESULT':'{"test":null}'})

deviceinfotest = executable('deviceinfotest', 'deviceinfo.cpp', header_tgts, dependencies: libmist_dep)
test('DeviceInfo empty arrays serialize as arrays', deviceinfotest, suite: 'Device', args: ['empty_json_arrays'])
test('DeviceInfo analytics populated roundtrip', deviceinfotest, suite: 'Device', args: ['analytics_roundtrip_populated'])
test('DeviceInfo analytics partial JSON defaults', deviceinfotest, suite: 'Device', args: ['analytics_partial_from_json'])
test('DeviceInfo stream roundtrip', deviceinfotest, suite: 'Device', args: ['stream_roundtrip'])
test('DeviceInfo protocol capability flags roundtrip', deviceinfotest, suite: 'Device', args: ['protocol_capability_flags_roundtrip'])
test('DeviceInfo protocol helper methods', deviceinfotest, suite: 'Device', args: ['protocol_helper_methods'])

viscacaptest = executable('viscacaptest', 'visca_capabilities.cpp', header_tgts, dependencies: libmist_dep)
test('VISCA response validation table', viscacaptest, suite: 'Device', args: ['response_validation_table'])
test('VISCA capability features include new controls', viscacaptest, suite: 'Device', args: ['query_capabilities_features'])
test('VISCA supported commands include new controls', viscacaptest, suite: 'Device', args: ['query_capabilities_supported_commands'])
test('VISCA createDevice uses protocol endpoint', viscacaptest, suite: 'Device', args: ['create_device_from_protocol_endpoint'])
test('VISCA createDevice fallback defaults', viscacaptest, suite: 'Device', args: ['create_device_fallback_defaults'])
test('VISCA setAddress validation and trim', viscacaptest, suite: 'Device', args: ['set_address_validation_and_trim'])
test('VISCA setAddress port rules', viscacaptest, suite: 'Device', args: ['set_address_port_rules'])
test('VISCA over-IP framing decoder', viscacaptest, suite: 'Device', args: ['over_ip_decoder'])

discoverydeps = [libmist_dep]
if have_ndi
  discoverydeps += [ndi_sdk_dep, ndi_lib_dep]
endif
if have_libxml2
  discoverydeps += [onvif_lib_dep, libxml2]
endif

discoveryunittest = executable('discoveryunittest',
                               files('controller_discovery_unit.cpp', '../src/controller/controller_discovery_utils.cpp'),
                               header_tgts,
                               dependencies: discoverydeps)
test('Discovery helper extractCleanIP table', discoveryunittest, suite: 'Device', args: ['extract_clean_ip_table'])
test('Discovery helper updateDeviceInfo merge', discoveryunittest, suite: 'Device', args: ['update_device_info_merge'])
test('Discovery helper updateDeviceInfo status rule', discoveryunittest, suite: 'Device', args: ['update_device_info_status_rule'])
test('Discovery helper createPTZ pan tilt zoom clamp', discoveryunittest, suite: 'Device', args: ['create_ptz_pan_tilt_zoom_clamp'])
test('Discovery helper createPTZ preset and other actions', discoveryunittest, suite: 'Device', args: ['create_ptz_preset_and_other_actions'])
test('Discovery protocol endpoint identities', discoveryunittest, suite: 'Device', args: ['protocol_endpoint_ids'])

if have_libxml2
  soaponviftest = executable('soaponviftest', 'soap_onvif.cpp', header_tgts, dependencies: [libmist_dep, onvif_lib_dep, libxml2])
  test('SOAP ONVIF getFullActionUri', soaponviftest, suite: 'SOAP', args: ['get_full_action_uri'])
  test('SOAP ONVIF addServiceNamespaces', soaponviftest, suite: 'SOAP', args: ['add_service_namespaces'])
  test('SOAP ONVIF addStandardHeaders', soaponviftest, suite: 'SOAP', args: ['add_standard_headers'])
  test('SOAP ONVIF addSecurityHeader uses digest', soaponviftest, suite: 'SOAP', args: ['add_security_header_uses_digest'])
  test('SOAP ONVIF generateUUID format', soaponviftest, suite: 'SOAP', args: ['generate_uuid_format'])
  test('SOAP ONVIF parse node lifetime', soaponviftest, suite: 'SOAP', args: ['parse_node_lifetime'])
  test('SOAP ONVIF password redaction', soaponviftest, suite: 'SOAP', args: ['redact_passwords'])

  xmldoctest = executable('xmldoctest', 'xml_document.cpp', header_tgts, dependencies: [libmist_dep, onvif_lib_dep, libxml2])
  test('XML node move assignment tree integrity', xmldoctest, suite: 'XML', args: ['node_move_assignment_tree_integrity'])
  test('XML document copy constructor deep copy', xmldoctest, suite: 'XML', args: ['copy_constructor_deep_copy'])
  test('XML document copy assignment deep copy', xmldoctest, suite: 'XML', args: ['copy_assignment_deep_copy'])
  test('XML namespaced node creation', xmldoctest, suite: 'XML', args: ['namespaced_node_creation'])
  test('XML external entity loading disabled', xmldoctest, suite: 'XML', args: ['external_entity_disabled'])
endif

urltest = executable('urltest', 'url.cpp', header_tgts, dependencies: libmist_dep)
urltest_vm = {'T_PATH':'', 'T_QUERY':'', 'T_FRAG':'', 'T_USER':'', 'T_PASS':'', 'T_NORM':'', 'T_EXT':''}
urltest_v = urltest_vm + {'T_PROTO':'', 'T_HOST':'', 'T_PORT':'0'}
test('HTTPS URL with parent directory', urltest, suite: 'URL parser',
      env: urltest_v + {'T_PROTO':'https', 'T_HOST':'google.com', 'T_PORT':'443', 'T_PATH':'directory/', 'T_NORM':'https://google.com/directory/'},
      args: ['https://google.com/directory/subdirectory/..'])
test('Partially cancelled out path', urltest, suite: 'URL parser',
      env: urltest_v + {'T_PROTO':'http', 'T_HOST':'root', 'T_PORT':'80', 'T_PATH':'home/mo', 'T_NORM':'http://root/home/mo'},
      args: ['http://root/home/schmerkel/../mo'])
urltest_relpath = urltest_v + {'T_PROTO':'https', 'T_HOST':'relpath.com', 'T_PORT':'443', 'T_NORM':'https://relpath.com/'}
test('Fully cancelled out path', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/rel/lang/../..'])
test('Current directory reference stripping', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/rel/./..'])
test('Empty directory stripping', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/////'])
test('Numerical path deletion', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/123/..'])
test('Leading single char path deletion', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/a/..'])
test('Trailing URL current dir path deletion', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/.'])
test('Trailing file current dir path deletion', urltest, suite: 'URL parser',
      env: urltest_v + {'T_PATH':'bla/', 'T_NORM':'/bla/'},
      args: ['///bla/.'])
test('Extension', urltest, suite: 'URL parser',
      env: urltest_v + {'T_EXT':'mp4', 'T_PATH':'test.mp4', 'T_NORM':'/test.mp4'},
      args: ['///test.mp4'])
test('Parent of root directory', urltest, suite: 'URL parser',
      env: urltest_relpath,
      args: ['https://relpath.com/rel/../..'])
test('All URL components present', urltest, suite: 'URL parser',
      env: {'T_PROTO':'prot', 'T_HOST':'a.bc', 'T_PORT':'3000', 'T_PATH':'path/to/some/file.cpp', 'T_QUERY':'bool=true&int=3', 'T_FRAG':'frag', 'T_USER':'uname', 'T_PASS':'pwd', 'T_NORM':'prot://uname:pwd@a.bc:3000/path/to/some/file.cpp?bool=true&int=3#frag'},
      args: ['prot://uname:pwd@a.bc:3000/path/to/err/../some/file.cpp?bool=true&int=3#frag'])
test('Unknown port for custom protocol', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':'path/', 'T_NORM':'prot://authority.nl/path/'},
      args : ['prot://authority.nl/path/weird/./..'])
test('Query/fragment chars before ? char (escaped)', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':'p&a=t#h/', 'T_NORM':'prot://authority.nl/p%26a=t%23h/'},
      args : ['prot://authority.nl/p%26a=t%23h/'])
test('Query/fragment chars before ? char (unescaped)', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':'p&a=t', 'T_FRAG':'h/', 'T_NORM':'prot://authority.nl/p%26a=t#h/'},
      args : ['prot://authority.nl/p&a=t#h/'])
test('Path with spaces', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':'p at!h/', 'T_NORM':'prot://authority.nl/p%20at!h/'},
      args : ['prot://authority.nl/p%20at%21h/'])
test('Escaped characters', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':' !"#$%&()/*+,-.//0123456789/:;<=>?@/', 'T_NORM':'prot://authority.nl/%20!%22%23$%25%26()/*%2b,-.//0123456789/:;%3c=%3e%3f@/'},
      args : ['prot://authority.nl/%20%21%22%23%24%25%26%28%29/%2A%2B%2C%2D%2E%2F/%30%31%32%33%34%35%36%37%38%39/%3A%3B%3C%3D%3E%3F%40/'])
test('Linking / Absolute', urltest, suite: 'URL parser',
      env : urltest_vm + {'T_PATH':'sub1/sub2/', 'T_NORM':'/sub1/sub2/'},
      args : ['file://google.com/doe/iets', '/sub1/sub2/'])
test('Linking / Relative', urltest, suite: 'URL parser',
      env : urltest_vm + {'T_PATH':'sub1/sub2/www.wiki.com/anders', 'T_NORM':'/sub1/sub2/www.wiki.com/anders'},
      args : ['file://google.com/doe/iets', '/sub1/sub2/', 'www.wiki.com/anders'])
test('Linking / Relative with current and parent dir', urltest, suite: 'URL parser',
      env : urltest_vm + {'T_PATH':'sub1/sub2/relatief/', 'T_NORM':'/sub1/sub2/relatief/'},
      args : ['file://google.com/doe/iets', '/sub1/sub2/', 'www.wiki.com/anders', './../relatief/'])
test('Linking / Relative file in absolute directory', urltest, suite: 'URL parser',
      env : urltest_vm + {'T_PATH':'absoluut/relatiefFile', 'T_NORM':'/absoluut/relatiefFile'},
      args : ['file://google.com/doe/iets', '/sub1/sub2/', 'www.wiki.com/anders', './../relatief/', '/absoluut/', 'relatiefFile'])
test('Linking / Protocol switch', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'http', 'T_HOST':'www.wiki.com', 'T_PORT':'80', 'T_NORM':'http://www.wiki.com/'},
      args : ['file://google.com/doe/iets', '/absoluut/', 'relatiefFile', 'http://www.wiki.com'])
test('Linking / Protocol absolute', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'http', 'T_HOST':'example.com', 'T_PORT':'80', 'T_NORM':'http://example.com/'},
      args : ['http://www.wiki.com', '//example.com'])
test('UTF-8 emoji in path', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'authority.nl', 'T_PATH':'😋😄😡😵/', 'T_NORM':'prot://authority.nl/%f0%9f%98%8b%f0%9f%98%84%f0%9f%98%a1%f0%9f%98%b5/'},
      args : ['prot://authority.nl/😋😄😡😵/'])
test('UTF-8 emoji in file', urltest, suite: 'URL parser',
      env : urltest_v + {'T_HOST':'', 'T_PATH':'🐇.ts', 'T_NORM':'/🐇.ts', 'T_EXT':'ts'},
      args : ['/🐇.ts'])
test('UTF-8 reverse char in path', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'prot', 'T_HOST':'a.nl', 'T_PATH':'reverse‏reverse/', 'T_NORM':'prot://a.nl/reverse%e2%80%8freverse/'},
      args : ['prot://a.nl/reverse%E2%80%8Freverse/'])
test('IPv6 address', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'https', 'T_HOST':'2001:db8::1', 'T_PORT':'159', 'T_NORM':'https://[2001:db8::1]:159/'},
      args : ['https://[2001:db8::1]:159/'])
test('IPv6 address with non-numeric port', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'https', 'T_HOST':'2001:db8::aa', 'T_PORT':'443', 'T_NORM':'https://[2001:db8::aa]/'},
      args : ['https://[2001:db8:]:aa/'])
test('Bare IPv6 address', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'https', 'T_HOST':'2001:db8::1', 'T_PORT':'159', 'T_NORM':'https://[2001:db8::1]:159/'},
      args : ['https://2001:db8::1:159/'])
test('Bare hexadecimal IPv6 address', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'https', 'T_HOST':'2001:db8::aa', 'T_PORT':'443', 'T_NORM':'https://[2001:db8::aa]/'},
      args : ['https://2001:db8::aa/'])
test('Username but no password', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'http', 'T_HOST':'b', 'T_PORT':'80', 'T_USER':'a', 'T_NORM':'http://a@b/'},
      args : ['http://a@b'])
test('Username and password linking', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'http', 'T_HOST':'c', 'T_PORT':'80', 'T_PASS':'b', 'T_USER':'a', 'T_NORM':'http://a:b@c/test', 'T_PATH':'test'},
      args : ['http://a:b@c', 'test'])
test('Username but no password linking', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'http', 'T_HOST':'c', 'T_PORT':'80', 'T_USER':'a', 'T_NORM':'http://a@c/test', 'T_PATH':'test'},
      args : ['http://a@c', 'test'])
test('Protocol-absolute base', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'', 'T_HOST':'test', 'T_NORM':'//test/'},
      args : ['--direct', '//test'])
test('Bare port number', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PORT':'42', 'T_NORM':'//:42/'},
      args : ['--direct', '42'])
test('Bare port number linking', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PORT':'42', 'T_NORM':'//:42/test', 'T_PATH':'test'},
      args : ['--direct', '42', 'test'])
test('Query string without path', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'', 'T_HOST':'test', 'T_QUERY':'test=test', 'T_NORM':'//test/?test=test'},
      args : ['--direct', '//test?test=test'])
test('RTMP IPv6 address', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'rtmp', 'T_HOST':'2001:db8::1', 'T_PORT':'1935', 'T_NORM':'rtmp://[2001:db8::1]/'},
      args : ['rtmp://[2001:db8::1]/'])
test('RTMPS', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'rtmps', 'T_HOST':'2001:db8::1', 'T_PORT':'443', 'T_NORM':'rtmps://[2001:db8::1]/'},
      args : ['rtmps://[2001:db8::1]/'])
test('DTSC', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'dtsc', 'T_HOST':'2001:db8::1', 'T_PORT':'4200', 'T_NORM':'dtsc://[2001:db8::1]/'},
      args : ['dtsc://[2001:db8::1]/'])
test('RTSP', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'rtsp', 'T_HOST':'2001:db8::1', 'T_PORT':'554', 'T_NORM':'rtsp://[2001:db8::1]/'},
      args : ['rtsp://[2001:db8::1]/'])
test('RTSP linking', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'rtsp', 'T_HOST':'2001:db8::1', 'T_PORT':'554', 'T_NORM':'rtsp://[2001:db8::1]/test', 'T_PATH':'test'},
      args : ['rtsp://[2001:db8::1]/', 'test'])
test('SRT default port and resource path', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'srt', 'T_HOST':'relay.example', 'T_PORT':'8889', 'T_PATH':'live/camera', 'T_NORM':'srt://relay.example/live/camera'},
      args : ['srt://relay.example:8889/live/camera'])
test('SRT non-default port and resource path', urltest, suite: 'URL parser',
      env : urltest_v + {'T_PROTO':'srt', 'T_HOST':'relay.example', 'T_PORT':'9000', 'T_PATH':'live/camera', 'T_NORM':'srt://relay.example:9000/live/camera'},
      args : ['srt://relay.example:9000/live/camera'])



dtsc_sizing_test = executable('dtsc_sizing_test', 'dtsc_sizing.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC Sizing Test', dtsc_sizing_test)

chunked_empty_write_test = executable('chunked_empty_write_test', 'chunked_empty_write_unit.cpp', header_tgts,
  dependencies: libmist_dep)
test('Chunked uploads keep going past empty writes', chunked_empty_write_test, suite: 'DTSC')

iolivepageflip_test = executable('iolivepageflip_test', ['io_live_page_flip_unit.cpp', io_cpp], header_tgts,
  dependencies: libmist_dep)
test('Live page flips read the meta being buffered into', iolivepageflip_test, suite: 'DTSC')
test('Live subtitles start without producer key flags', iolivepageflip_test, args: ['subtitle'], suite: 'DTSC')
test('The index only lists live frames that fit on their page', iolivepageflip_test, args: ['full'], suite: 'DTSC')
test('Live frames that are not stored count as lost', iolivepageflip_test, args: ['lost'], suite: 'DTSC')
test('Reserved live pages fit the 32-bit sizes in the page list', iolivepageflip_test, args: ['reserve'], suite: 'DTSC')
test('Live tracks with oversized data pages leave shared memory for other tracks', iolivepageflip_test, args: ['growth'], suite: 'DTSC')
if host_machine.system() == 'linux'
  iolivepageshm_test = executable('iolivepageshm_test', ['io_live_page_shm_unit.cpp', io_cpp], header_tgts,
    dependencies: libmist_dep)
  test('Live writers refuse frames and keep their index when shared memory runs out', find_program('python3'),
       args: [files('live_page_shm_exhaustion.py'), iolivepageshm_test], suite: 'DTSC', timeout: 120)
endif

dtsc_reload_window_test = executable('dtsc_reload_window_test', 'dtsc_reload_window_unit.cpp', header_tgts,
  dependencies: libmist_dep)
test('A track stays readable while its writer replaces its metadata page', dtsc_reload_window_test, suite: 'DTSC')

dtsc_health_unloaded_source_test = executable('dtsc_health_unloaded_source_test', 'dtsc_health_unloaded_source_unit.cpp',
  header_tgts, dependencies: libmist_dep)
test('Stream health describes a track whose source track page is not loaded', dtsc_health_unloaded_source_test,
  suite: 'DTSC')

process_graph_candidates_test = executable('process_graph_candidates_test', 'process_graph_candidates_unit.cpp', header_tgts,
  dependencies: libmist_dep)
test('Processing graph candidates are sized once instead of growing on every check', process_graph_candidates_test,
     suite: 'DTSC')

dtsc_part_time_test = executable('dtsc_part_time_test', 'dtsc_part_time_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC part time skips deleted keys', dtsc_part_time_test)
dtsc_long_gap_test = executable('dtsc_long_gap_test', 'dtsc_long_gap_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC part durations span packet gaps of 65.536 s or more', dtsc_long_gap_test, suite: 'DTSC')
dtsc_part_layout_test = executable('dtsc_part_layout_test', 'dtsc_part_layout_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC part tables of 16-bit and 24-bit layouts resolve every part in pages and headers', dtsc_part_layout_test,
     suite: 'DTSC')
dtsc_key_index_test = executable('dtsc_key_index_test', 'dtsc_key_index_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC key lookup past a live track end resolves to the newest key', dtsc_key_index_test, suite: 'DTSC')
dtsc_key_lookup_scale_test = executable('dtsc_key_lookup_scale_test', 'dtsc_key_lookup_scale_unit.cpp', header_tgts,
                                         dependencies: libmist_dep)
test('DTSC key lookups and limited key lists stay logarithmic over a six hour track', dtsc_key_lookup_scale_test,
     suite: 'DTSC', timeout: 120)

http_response_test = executable('http_response_test', 'http_response.cpp', header_tgts, dependencies: libmist_dep)
test('HTTP response persistence and framing', http_response_test, suite: 'HTTP parser')

http_request_target_test = executable('http_request_target_test', 'http_request_target.cpp', header_tgts, dependencies: libmist_dep)
test('HTTP request target keeps composed query', http_request_target_test, suite: 'HTTP parser')
httprequestinjectiontest = executable('httprequestinjectiontest', 'http_request_injection_unit.cpp', header_tgts,
                                      dependencies: libmist_dep)
test('An address or header value cannot add to an HTTP request', httprequestinjectiontest, suite: 'HTTP parser',
     timeout: 120)

hls_live_window_test = executable('hls_live_window_test', 'hls_live_window.cpp', header_tgts, dependencies: libmist_dep)
test('CMAF HLS playlist generator', hls_live_window_test, suite: 'HLS')
if host_machine.system() == 'linux'
  globalconfigopen_preload = shared_module('globalconfigopen_preload', 'global_config_open_preload.cpp',
                                           cpp_args: '-fno-sanitize=all',
                                           dependencies: ccpp.find_library('dl', required: false))
  hls_playlist_clock_test = executable('hls_playlist_clock_test', 'hls_playlist_clock_unit.cpp', header_tgts,
                                       dependencies: [libmist_dep, ccpp.find_library('dl', required: false)])
  test('A live HLS playlist reads the system boot time once, not once per segment', hls_playlist_clock_test,
       env: ['LD_PRELOAD=' + globalconfigopen_preload.full_path()], depends: globalconfigopen_preload,
       suite: 'HLS', timeout: 30)
endif

cmaf_muxed_test = executable('cmaf_muxed_test', 'cmaf_muxed.cpp', header_tgts, dependencies: libmist_dep)
test('CMAF muxed fragment structure', cmaf_muxed_test, suite: 'CMAF')

bitwritertest = executable('bitwritertest', 'bitwriter.cpp', header_tgts, dependencies: libmist_dep)
test('bitWriter Test', bitwritertest)

httpparsertest = executable('httpparsertest', 'http_parser.cpp', header_tgts, dependencies: libmist_dep)
test('GET request for /', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'GET / HTTP/1.1\n\n', 'T_COUNT':'1'})
test('GET request for / with carriage returns', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'GET / HTTP/1.1\r\n\r\n', 'T_COUNT':'1'})
test('POST request to /, raw body', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'POST / HTTP/1.1\nContent-Length: 4\nContent-Type: text/plain\n\ntest', 'T_COUNT':'1'})
test('POST request to /, urlencoded body', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'POST / HTTP/1.1\nContent-Length: 28\nContent-Type: application/x-www-form-urlencoded\n\nfoo=bar&banana=sauce&cookies', 'T_COUNT':'1'})
test('Blank HTTP response, closed connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\nContent-Length: 0\n\n', 'T_COUNT':'1'})
test('Blank HTTP response, lingering connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\nContent-Length: 0\n\n', 'T_LINGER':'1', 'T_COUNT':'1'})
test('Simple HTTP response, closed connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\nContent-Length: 4\n\ntest', 'T_COUNT':'1'})
test('Simple HTTP response, lingering connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\nContent-Length: 4\n\ntest', 'T_LINGER':'1', 'T_COUNT':'1'})
test('Simple HTTP response, no length, closed connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\n\ntest', 'T_COUNT':'1'})
test('Simple HTTP response, no length, lingering connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nDate: Thu, 15 Jun 2023 21:34:06 GMT\n\ntest', 'T_LINGER':'1', 'T_COUNT':'0'})
test('Chunked HTTP response, closed connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nTransfer-Encoding: chunked\n\n1\nt\n3\nest\n0\n\n', 'T_COUNT':'1'})
test('Chunked HTTP response, lingering connection', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'HTTP/1.1 200 OK\nTransfer-Encoding: chunked\n\n1\nt\n3\nest\n0\n\n', 'T_LINGER':'1', 'T_COUNT':'1'})
test('Two pipelined GET requests are two requests', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'GET /a HTTP/1.1\r\nHost: x\r\n\r\nGET /b HTTP/1.1\r\nHost: x\r\n\r\n', 'T_STRING':'1', 'T_COUNT':'2'})
test('A GET request with a length and a pipelined GET are two requests', httpparsertest, suite: 'HTTP parser', env: {'T_HTTP':'GET /a HTTP/1.1\r\nContent-Length: 4\r\n\r\nbodyGET /b HTTP/1.1\r\n\r\n', 'T_STRING':'1', 'T_COUNT':'2'})

amftest = executable('amftest', 'amf.cpp', header_tgts, dependencies: libmist_dep)
test('AMF parser', amftest, suite: 'AMF parser', protocol:'tap')

if have_onnx
  onnxtrackertest = executable('onnxtrackertest', 'onnx_tracker.cpp', header_tgts,
                              dependencies: [libmist_dep, onnx_dep, onnx_libs],
                              override_options: onnx_cpp_std)
  test('ONNX Kalman tracking initializes and updates portable matrices', onnxtrackertest, suite: 'ONNX')
  # build_openvino_plugin.sh runs this probe against a built OpenVINO plugin; building it here keeps
  # it compiling against the locked ONNX Runtime headers and gives clang-tidy its compile command.
  executable('onnxopenvinocpuprobe', 'onnx_openvino_cpu.cpp', dependencies: onnx_libs,
             override_options: onnx_cpp_std)
  test('OpenVINO hardware runners expose present GPU and NPU device nodes', find_program('python3'),
       args: [meson.project_source_root() / 'test/onnx_device_mounts.py'], suite: 'ONNX')
  test('Native ONNX bundles declare profile driver dependencies', find_program('python3'),
       args: [meson.project_source_root() / 'test/onnx_native_bundle.py'], suite: 'ONNX')
  test('Source ONNX builds retain accelerator targets and custom CUDA architectures', find_program('python3'),
       args: [meson.project_source_root() / 'test/onnx_source_build.py'], suite: 'ONNX')
  test('Verified model-pack manifest', find_program('sh'),
       args: [meson.project_source_root() / 'test/onnx_model_manifest.sh',
              meson.project_source_root() / 'scripts/ONNX/models.manifest.tsv',
              meson.project_source_root() / 'scripts/ONNX/dependencies.lock.tsv'],
       suite: 'ONNX')
  test('Verified model cache is atomic and repairs corruption', find_program('sh'),
       args: [meson.project_source_root() / 'test/onnx_model_cache.sh',
              meson.project_source_root() / 'scripts/ONNX/prepare_models.sh'],
       suite: 'ONNX')
  onnxtensorwiretest = executable('onnxtensorwiretest', 'onnx_tensor_wire.cpp', header_tgts,
                                  dependencies: [libmist_dep, onnx_dep, onnx_libs],
                                  override_options: onnx_cpp_std)
  test('ONNXTENSOR binary codec round-trip and validation', onnxtensorwiretest, suite: 'ONNX')
  onnxresultschematest = executable('onnxresultschematest', 'onnx_result_schema.cpp', header_tgts,
                                    dependencies: [libmist_dep, onnx_dep, onnx_libs],
                                    override_options: onnx_cpp_std)
  test('ONNX result schema v1 and 64-bit timestamps', onnxresultschematest, suite: 'ONNX')
  onnxsidecartest = executable('onnxsidecartest', 'onnx_sidecar.cpp', header_tgts,
                               dependencies: [libmist_dep, onnx_dep, onnx_libs],
                               override_options: onnx_cpp_std)
  test('Model sidecar parsing (labels + preprocessor config)', onnxsidecartest, suite: 'ONNX')
  onnxinputpinstest = executable('onnxinputpinstest', 'onnx_input_pins.cpp', header_tgts,
                                 dependencies: [libmist_dep, onnx_dep, onnx_libs],
                                 override_options: onnx_cpp_std)
  test('Fed input shapes pin symbolic dims; the OpenVINO cache falls back and is keyed per device name', onnxinputpinstest, suite: 'ONNX')
  onnxopenvinofallbacktest = executable('onnxopenvinofallbacktest', ['onnx_openvino_fallback.cpp', '../lib/onnx_cache.cpp'], header_tgts,
                                        dependencies: [libmist_dep, onnx_libs],
                                        override_options: onnx_cpp_std)
  test('OpenVINO falls back to a compiled-in provider when the plugin is unavailable', onnxopenvinofallbacktest, suite: 'ONNX')
  onnxcompilecachetest = executable('onnxcompilecachetest', ['onnx_compile_cache.cpp', '../lib/onnx_cache.cpp'], header_tgts,
                                    dependencies: [libmist_dep, onnx_libs],
                                    override_options: onnx_cpp_std)
  test('OpenVINO cache hits avoid compiler locks and stale unbounded blobs', onnxcompilecachetest,
       suite: 'ONNX', timeout: 60, is_parallel: false, priority: after_parallel)
  onnxfbanktest = executable('onnxfbanktest', 'onnx_fbank.cpp', header_tgts,
                             dependencies: [libmist_dep, onnx_dep, onnx_libs],
                             override_options: onnx_cpp_std)
  test('Kaldi fbank frontend vs torchaudio reference', onnxfbanktest, suite: 'ONNX')
  # Compiles the windower source directly (no ORT dependency): fixed-chunk pops,
  # timestamps, and discontinuity detection.
  onnxwindowertest = executable('onnxwindowertest', 'onnx_audio_windower.cpp', header_tgts,
                                dependencies: libmist_dep)
  test('AudioWindower fixed chunks + discontinuity detection', onnxwindowertest, suite: 'ONNX')
  # Manual-use tool (not a unit test): loads a model like MistProcONNX does and prints
  # the resolved type/labels/preprocessing, then runs one synthetic-frame inference.
  onnxmodelprobe = executable('onnxmodelprobe', 'onnx_model_probe.cpp', header_tgts,
                              dependencies: [libmist_dep, onnx_dep, onnx_libs],
                              override_options: onnx_cpp_std)
  # Manual-use tool: same for single-file audio models (VAD/classification/tagging/
  # embedding), driving them with synthetic audio and checking state-loop behavior.
  onnxaudioprobe = executable('onnxaudioprobe', 'onnx_audio_probe.cpp', header_tgts,
                              dependencies: [libmist_dep, onnx_dep, onnx_libs],
                              override_options: onnx_cpp_std)
endif

#abst_test = executable('abst_test', 'abst_test.cpp', dependencies: libmist_dep)
#test('MP4::ABST Test', abst_test)

http_large_file_test = executable('http_large_file_test', 'http_large_file.cpp', header_tgts, dependencies: libmist_dep)
test('Large HTTP lengths preserve metadata and ranged reads', http_large_file_test, suite: 'HTTP parser', timeout: 30)

tsassemblerstridetest = executable('tsassemblerstridetest', 'ts_assembler_stride_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Transport streams retain packet boundaries across 188 and 192 byte chunks', tsassemblerstridetest, suite: 'MPEG-TS')

mp4codecconfigtest = executable('mp4codecconfigtest', 'mp4_codec_config_payload_unit.cpp', header_tgts,
                                dependencies: libmist_dep)
test('Codec configuration boxes keep their header when their payload shrinks', mp4codecconfigtest, suite: 'MP4')
mp4uploadcodectest = executable('mp4uploadcodectest', 'mp4_upload_codec_unit.cpp', header_tgts, dependencies: libmist_dep)
test('MP4 upload codec object types are not mislabeled as H264', mp4uploadcodectest, suite: 'MP4')

ac3test = executable('ac3test', 'ac3_unit.cpp', header_tgts, dependencies: libmist_dep)
test('AC3 and EAC-3 headers preserve surround metadata and DEC3', ac3test, suite: 'audio')
test('EAC-3 dependent substreams retain 7.1 channel metadata', ac3test, args: ['dependent'], suite: 'audio')



dtscrotationtest = executable('dtscrotationtest', 'dtsc_rotation_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC rotation survives metadata transport and copying', dtscrotationtest, suite: 'DTSC')

if get_option('WITH_AV')
  avorientationhwtest = executable('avorientationhwtest', 'process_av_orientation_hw.cpp', header_tgts, dependencies: [libmist_dep, av_libs])
  test('AV orientation filter registry', avorientationhwtest, args: ['registry'], suite: 'AV')
  if host_machine.system() == 'darwin'
    test('AV hardware orientation vt keeps all eight transforms on device', avorientationhwtest,
         args: ['vt'], suite: 'AV', timeout: 60)
  endif
  avrotationtest = executable('avrotationtest', 'process_av_rotation_unit.cpp', header_tgts, dependencies: [libmist_dep, av_libs])
  test('AV rotation scales display geometry and rotates planar and packed formats', avrotationtest, suite: 'AV')
endif

upload_metadata_probes = []
foreach upload_input : ['mp4', 'ebml', 'ts']
  upload_metadata_probes += executable('uploadmetaprobe_' + upload_input,
             ['upload_metadata_probe.cpp', '../src/input/input.cpp', '../src/input/input_' + upload_input + '.cpp', io_cpp],
             header_tgts, dependencies: libmist_dep,
             cpp_args: ['-DINPUTTYPE="../src/input/input_' + upload_input + '.h"'])
endforeach
if get_option('WITH_AV')
  upload_metadata_probes += executable('uploadmetaprobe_av',
             ['upload_metadata_probe.cpp', '../src/input/input.cpp', '../src/input/input_av.cpp', io_cpp],
             header_tgts, dependencies: [libmist_dep, av_codec_map_dep], cpp_args: ['-DINPUTTYPE="../src/input/input_av.h"'])
endif

ebmlrotationtest = executable('ebmlrotationtest', 'ebml_rotation_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Matroska projection rotation preserves exact element lengths', ebmlrotationtest, suite: 'EBML')
media_test_deps = upload_metadata_probes
foreach media_target : ['MistProcAV', 'MistProcThumbs', 'MistProcLivepeer', 'MistOutEBML', 'MistOutJPG', 'MistOutCMAF', 'MistOutMP4', 'MistOutHTTP', 'MistInMP4', 'MistInEBML', 'MistInAV', 'MistInBuffer', 'MistInTS', 'MistController', 'MistSession', 'MistUtilNuke', 'MistUtilTrigger']
  if exec_tgts.has_key(media_target)
    media_test_deps += [exec_tgts[media_target]]
  endif
endforeach
if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('A Matroska upload recording declares every ladder rendition in its header', find_program('python3'),
       args: [files('mkv_processing_header_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('Upload containers preserve video codecs, surround audio and subtitle durations', find_program('python3'),
       args: [files('upload_formats_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('H264 display orientation rotates processing and thumbnails', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  test('All eight orientations produce upright ladder and thumbnail pixels', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: ['MIST_ORIENTATION_ALL=1'], depends: media_test_deps, suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  highdepthbackends = [['sw', 'in software']]
  if host_machine.system() == 'darwin'
    highdepthbackends += [['hw', 'with VideoToolbox']]
  endif
  foreach source : [['main10', 'An HEVC Main 10 source'], ['422', 'An HEVC 10-bit 422 source']]
    foreach backend : highdepthbackends
      test(source[1] + ' becomes 8-bit 420 H.264 at its own size and scaled ' + backend[1], find_program('python3'),
           args: [files('process_av_high_depth_integration.py'), meson.project_build_root(), ffmpeg_program,
                  ffprobe_program, source[0], backend[0]],
           depends: media_test_deps, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
    endforeach
  endforeach
  foreach source : [['8bit', 'An 8-bit HEVC source'], ['main10', 'An HEVC Main 10 source'], ['422', 'An HEVC 10-bit 422 source']]
    test(source[1] + ' becomes 8-bit 420 AV1 at its own size and scaled in software', find_program('python3'),
         args: [files('process_av_high_depth_integration.py'), meson.project_build_root(), ffmpeg_program,
                ffprobe_program, source[0], 'sw', 'AV1'],
         depends: media_test_deps, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
  endforeach
  if host_machine.system() == 'darwin'
    test('Automatic macOS processing tries hardware before software', find_program('python3'),
         args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: {'MIST_ROTATION_ACCEL': 'auto', 'MIST_ROTATION_CASE': 'H264:90'},
         depends: media_test_deps, suite: 'Processing', timeout: 60, is_parallel: test_isolation)
    test('Actual VideoToolbox transcoder preserves all eight orientations on hardware', find_program('python3'),
         args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: {'MIST_ROTATION_ACCEL': 'hw', 'MIST_ORIENTATION_ALL': '1'},
         depends: media_test_deps, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
  endif
  foreach orientation_case : ['H264:0:1', 'H264:180:1']
    test('AV demuxed mirror ' + orientation_case + ' produces upright pixels', find_program('python3'),
         args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: ['MIST_ROTATION_CASE=' + orientation_case, 'MIST_ROTATION_CONTAINER=av'], depends: media_test_deps, suite: 'Processing', timeout: 60, is_parallel: test_isolation)
  endforeach
  foreach orientation_case : ['H264:90:1', 'H264:270:1']
    test('Matroska mirrored quarter turn ' + orientation_case + ' produces upright pixels', find_program('python3'),
         args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: ['MIST_ROTATION_CASE=' + orientation_case, 'MIST_ROTATION_CONTAINER=mkv'], depends: media_test_deps, suite: 'Processing', timeout: 60, is_parallel: test_isolation)
  endforeach
  test('MP4 Matroska and CMAF passthrough outputs preserve rotation', find_program('python3'),
       args: [files('rotation_passthrough_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  foreach passthrough_angle : ['0', '90', '180', '270']
    test('Mirrored passthrough ' + passthrough_angle + ' retains D4 in files and rotation only in CMAF', find_program('python3'),
         args: [files('rotation_passthrough_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: ['MIST_PASSTHROUGH_MIRROR=1', 'MIST_PASSTHROUGH_ANGLE=' + passthrough_angle], depends: media_test_deps, suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  endforeach
  foreach raw_format : ['NV12', 'YUYV', 'UYVY']
    test('Rotated H264 keeps delayed frames in raw ' + raw_format + ' output', find_program('python3'),
         args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: {'MIST_ROTATION_CASE': 'H264:90', 'MIST_ROTATION_OUTPUT': raw_format},
         depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  endforeach









  test('AAC channel layouts survive Opus processing at full duration', find_program('python3'),
       args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
endif

python_program = find_program('python3', required: false)
if host_machine.system() != 'windows' and python_program.found()
  ffmpeg_argument = ffmpeg_program.found() ? ffmpeg_program.full_path() : ''
  capacity_contracts = ['processing-capacity-wake', 'bandwidth', 'progressive-mp4', 'fragmented-mp4', 'fragmented-mp4-moof', 'record-mp4-no-b', 'record-mp4-av', 'record-mkv']
  if exec_tgts.has_key('MistOutWebRTC')
    capacity_contracts += ['webrtc-idle', 'webrtc-reload', 'stun-replies', 'whep-idle-timer']
    if host_machine.system() == 'linux'
      capacity_contracts += ['whep']
    endif
  endif
  timed_contracts = ['webrtc-idle', 'webrtc-reload']
  foreach contract : capacity_contracts
    test('Controller capacity lifecycle ' + contract, python_program,
         args: [files('controller_capacity_lifecycle_integration.py'), contract,
                exec_tgts.get('MistController'), ffmpeg_argument],
         depends: exec_tgts.values(), suite: 'Controller', timeout: 120,
         is_parallel: test_isolation and contract not in timed_contracts,
         priority: contract in timed_contracts ? after_parallel : 0)
  endforeach
endif

segmentedorientationtest = executable('segmentedorientationtest', ['segmented_orientation_unit.cpp', '../src/input/input.cpp', '../src/input/input_ismv.cpp', io_cpp], header_tgts, dependencies: libmist_dep)
test('Segmented MP4 ingestion composes all track and movie orientations', segmentedorientationtest, args: ['segment'], suite: 'MP4')
test('ISMV ingestion composes all track and movie orientations', segmentedorientationtest, args: ['ismv'], suite: 'MP4')

test('HLS MP4 initialization maps compose all track and movie orientations', segmentedorientationtest, args: ['init'], suite: 'MP4')


mp4unreadyaudiotest = executable('mp4unreadyaudiotest', ['mp4_unready_audio_unit.cpp', '../src/output/output.cpp', '../src/output/output_http.cpp', '../src/output/output_mp4.cpp', io_cpp], header_tgts, dependencies: libmist_dep)
test('MP4 keeps ready video while EAC-3 setup is unavailable', mp4unreadyaudiotest, suite: 'MP4')

idleleasetest = executable('idleleasetest', ['output_idle_lease_unit.cpp', '../src/output/output.cpp', io_cpp],
                           header_tgts, dependencies: libmist_dep)
test('A DVR reader registers before inspecting playable tracks', idleleasetest, suite: 'Processing', timeout: 90,
     is_parallel: test_isolation)

feedpausewaittest = executable('feedpausewaittest', ['output_feed_pause_wait_unit.cpp', '../src/output/output.cpp', io_cpp],
                               header_tgts, dependencies: libmist_dep)
test('A processing reader waits a full data wait after a feed pause ends', feedpausewaittest, suite: 'Processing')

processjitterwaittest = executable('processjitterwaittest', ['process_jitter_source_wait_unit.cpp', '../src/output/output.cpp', io_cpp],
                                   header_tgts, dependencies: libmist_dep)
test('Process tracks do not count the wait for their source as jitter', processjitterwaittest, suite: 'Processing',
     timeout: 90, is_parallel: false, priority: after_parallel)

vodpagefilltest = executable('vodpagefilltest', ['output_vod_page_fill_unit.cpp', '../src/output/output.cpp', io_cpp],
                             header_tgts, dependencies: libmist_dep)
test('A file reader waits for the rest of a page being loaded instead of reading on at the next page', vodpagefilltest,
     suite: 'Processing', is_parallel: test_isolation)

tracklosttest = executable('tracklosttest', ['output_track_lost_unit.cpp', '../src/output/output.cpp', io_cpp],
                           header_tgts, dependencies: libmist_dep)
test('A viewer waiting for a page survives the loss of its track when the input restarts', tracklosttest,
     suite: 'Processing', is_parallel: test_isolation)

livetrackendtest = executable('livetrackendtest', ['output_live_track_end_unit.cpp', '../src/output/output.cpp', io_cpp],
                              header_tgts, dependencies: libmist_dep)
test('A live reader whose source ended does not add a played-out track back while another plays on',
     livetrackendtest, suite: 'Processing', is_parallel: test_isolation)

livetrackresumetest = executable('livetrackresumetest', ['output_live_track_resume_unit.cpp', '../src/output/output.cpp', io_cpp],
                                 header_tgts, dependencies: libmist_dep)
test('A live reader whose producer comes back continues after the packets it sent without playing one again',
     livetrackresumetest, suite: 'Processing', is_parallel: test_isolation)

livetrackreseektest = executable('livetrackreseektest', ['output_live_track_reseek_unit.cpp', '../src/output/output.cpp', io_cpp],
                                 header_tgts, dependencies: libmist_dep)
test('A live reader that seeks its tracks again while one waits at its end plays every packet once per pass',
     livetrackreseektest, suite: 'Processing', is_parallel: test_isolation)

confwithdrawntest = executable('confwithdrawntest', ['processing_config_withdrawn_unit.cpp', '../src/output/output.cpp', io_cpp],
                               header_tgts, dependencies: libmist_dep)
test('A processing recording keeps its hold when the stream configuration page is removed', confwithdrawntest,
     suite: 'Processing', is_parallel: test_isolation)
inconfwithdrawntest = executable('inconfwithdrawntest',
                                 files('input_config_withdrawn_unit.cpp', '../src/input/input.cpp', '../src/io.cpp'),
                                 header_tgts, dependencies: libmist_dep)
test('An input leaves its processing buffer at the end of its source while the stream configuration page is removed',
     inconfwithdrawntest, suite: 'Processing', is_parallel: test_isolation)



binformstest = executable('binformstest', 'socket_binforms_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Numeric bandwidth exceptions work without configured address families', binformstest, suite: 'Sockets')

mp4sampleentrytest = executable('mp4sampleentrytest', 'mp4_sample_entry_unit.cpp', header_tgts, dependencies: libmist_dep)
test('MP4 sample entries with a wrong box size are counted to an end', mp4sampleentrytest, suite: 'MP4')

if get_option('WITH_AV') and python_program.found()
  test('FFmpeg codec mapping stays private and compiles once', python_program,
       args: [files('av_codec_build_contract.py'), meson.project_build_root()], suite: 'AV')
endif

if python_program.found()
  test('Sanitizer CI retains controller and processing coverage', python_program,
       args: [files('ci_capacity_contract.py')], suite: 'Build')
endif

test('EAC-3 access units aggregate dependent substream channels', ac3test, args: ['aggregate'], suite: 'audio')

test('Blu-ray extended PES preserves private audio', ac3test, args: ['pes-extension'], suite: 'MPEG-TS')

httpclosedsetuptest = executable('httpclosedsetuptest',
  ['http_closed_setup_unit.cpp', '../src/output/output.cpp', '../src/output/output_http.cpp', io_cpp],
  header_tgts, dependencies: libmist_dep)
test('Closed WHEP HTTP setup preserves the media inactivity reason', httpclosedsetuptest, suite: 'HTTP')

mp4fragmentoffsettest = executable('mp4fragmentoffsettest', 'mp4_fragment_offsets_unit.cpp', header_tgts,
                                 dependencies: libmist_dep)
test('Fragmented MP4 honors absolute TFHD and moof-relative offsets', mp4fragmentoffsettest, suite: 'MP4')

if get_option('WITH_AV')
  avhardwarepooltest = executable('avhardwarepooltest', 'process_av_hardware_unit.cpp', dependencies: av_libs)
  test('Hardware upload rejects a missing encoder frame pool', avhardwarepooltest, suite: 'AV')
  if host_machine.system() == 'darwin'
    test('Hardware upload preserves pixel buffers retained by an encoder', avhardwarepooltest,
         args: ['vt'], suite: 'AV')
  endif
endif

if get_option('WITH_AV')
  avcudadownloadtest = executable('avcudadownloadtest', 'process_av_cuda_unit.cpp', dependencies: av_libs)
  test('CUDA downloads preserve the actual software pixel format', avcudadownloadtest, suite: 'AV')
  avvtformattest = executable('avvtformattest', 'process_av_videotoolbox_unit.cpp', dependencies: av_libs)
  test('VideoToolbox format negotiation honors hardware-only decode', avvtformattest, suite: 'AV')
endif

dtscorientationtransporttest = executable('dtscorientationtransporttest', 'dtsc_orientation_transport_unit.cpp',
                                       header_tgts, dependencies: libmist_dep)
test('DTSC transport retains source orientation without rewriting pixels', dtscorientationtransporttest, suite: 'DTSC')


test('Live EBML packet oracle rejects missing or changed packets', find_program('python3'),
      args: files('live_ebml_packets_unit.py'), suite: 'EBML')


test('Fixture IPC owners preserve unrelated pages and child exit status', find_program('python3'),
     args: files('fixture_ipc_unit.py'), suite: 'Processing')

test('Fixture listen ports avoid the ephemeral range and never overlap', find_program('python3'),
     args: files('test_ports_unit.py'), suite: 'Build')

if get_option('WITH_AV') and ffmpeg_program.found()
  test('CPU 4K downscale retains fine detail above 40 dB', find_program('python3'),
       args: [files('process_av_scale_quality.py'), ffmpeg_program, avrotationtest], suite: 'AV', timeout: 30)
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Admitted 4K software encode retains threads lookahead and mbtree', find_program('python3'),
       args: [files('process_av_budget_quality.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
endif

if exec_tgts.has_key('MistProcLivepeer') and exec_tgts.has_key('MistProcAV')
  test('Transcoders declare the original source and the renditions it retains', find_program('python3'),
       args: [files('transcode_source_declaration.py'), exec_tgts.get('MistProcLivepeer'), exec_tgts.get('MistProcAV')],
       suite: 'Processing', timeout: 30)
endif

if exec_tgts.has_key('MistProcFFMPEG')
  test('Processor output declarations leave no runtime heartbeat pages', find_program('python3'),
       args: [files('process_declaration_ipc.py'), exec_tgts.get('MistProcFFMPEG')],
       suite: 'Processing', timeout: 30, is_parallel: test_isolation)
  if host_machine.system() == 'linux' and ffmpeg_program.found()
    foreach name, mode : {
      'The FFMPEG process encodes a rendition': 'plain',
      'The FFMPEG process encodes a rendition at its configured resolution': 'resized',
      'The FFMPEG process builds a layer with a path longer than 255 bytes': 'overlay',
      'The FFMPEG process does not run ffmpeg where it is not allowed': 'refused',
    }
      test(name, find_program('python3'),
           args: [files('ffmpeg_process_integration.py'), mode, meson.project_build_root(), ffmpeg_program],
           depends: [exec_tgts.get('MistProcFFMPEG'), exec_tgts['MistController'], exec_tgts['MistInMP4'],
                     exec_tgts['MistInBuffer'], exec_tgts['MistOutHTTP'], exec_tgts['MistSession'],
                     exec_tgts['MistUtilNuke']],
           suite: 'Processing', timeout: 120, is_parallel: test_isolation)
    endforeach
  endif
endif

if ffmpeg_program.found() and ffprobe_program.found()
  foreach kind : ['mp4', 'hls']
    test('Canonical EAC-3 survives actual ' + kind + ' passthrough', find_program('python3'),
         args: [files('eac3_passthrough_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, kind],
         depends: media_test_deps + upload_metadata_probes + [exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
endif

avdecoderpolicytest = executable('avdecoderpolicytest', 'process_av_decoder_policy_unit.cpp')
test('Hardware decoder device and session failures remain retryable', avdecoderpolicytest, suite: 'AV')

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Live zerolatency ignores admitted VOD lookahead', find_program('python3'),
       args: [files('process_av_budget_quality.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ENCODER_ZERO_LATENCY': '1'},
       depends: media_test_deps, suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
endif

test('Premature MP4 sample order exhaustion fails loudly', mp4unreadyaudiotest, args: ['missing-order'], suite: 'MP4')

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('AAC mono stays mono through Opus processing', find_program('python3'),
       args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_AUDIO_MONO': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
endif

dtscsocketpackettest = executable('dtscsocketpackettest', 'dtsc_socket_packet_unit.cpp', header_tgts,
                                  dependencies: libmist_dep)
test('Invalid DTSC packet headers end their connection', dtscsocketpackettest, suite: 'DTSC', timeout: 60)
dtscheadersizetest = executable('dtscheadersizetest', 'dtsc_header_size_unit.cpp', header_tgts, dependencies: libmist_dep)
test('DTSC header length matches valid and partless track selection', dtscheadersizetest, suite: 'DTSC')

if host_machine.system() == 'linux' and exec_tgts.has_key('MistOutWebRTC')
  webrtcshutdownaudit = shared_module('webrtcshutdownaudit', 'webrtc_shutdown_audit.cpp',
                                    dependencies: ccpp.find_library('dl', required: false))
  test('WebRTC signal handler owns the post-dup2 listener descriptor', find_program('python3'),
       args: [files('webrtc_shutdown_fd_integration.py'), exec_tgts.get('MistOutWebRTC'), webrtcshutdownaudit],
       suite: 'WebRTC', timeout: 30, is_parallel: test_isolation)
endif

if ffmpeg_program.found() and ffprobe_program.found()
  foreach playback : ['progressive-ac3', 'progressive-eac3', 'mkv-aac', 'mkv-ac3', 'mkv-eac3']
    test('TS container playback ' + playback, find_program('python3'),
         args: [files('eac3_passthrough_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, playback],
         depends: media_test_deps + upload_metadata_probes, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
endif

test('CI rejects registered media regressions that skip', find_program('python3'),
     args: [files('ci_inventory_results_integration.py'), meson.project_build_root()], suite: 'Build')
if host_machine.system() != 'windows'
  test('Release packages list every file with its SHA-256 hash', find_program('python3'),
       args: [files('package_manifest_integration.py'), meson.project_source_root(), meson.project_build_root()],
       suite: 'Build', timeout: 600, is_parallel: test_isolation)
endif


test('AC3 header parsing does not copy remaining PES payload', ac3test, args: ['bounded-parse'], suite: 'audio')
ebmlsubtitleinputtest = executable('ebmlsubtitleinputtest', 'ebml_subtitle_input_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Matroska UTF8 subtitles retain the upstream input mapping', ebmlsubtitleinputtest, suite: 'EBML')
rtmpcodecpolicytest = executable('rtmpcodecpolicytest', 'rtmp_codec_policy_unit.cpp', header_tgts, dependencies: libmist_dep)
test('RTMP enhanced audio advertises only codecs with packet writers', rtmpcodecpolicytest, suite: 'RTMP')
rtmpreplaceaudiotest = executable('rtmpreplaceaudiotest', 'rtmp_replace_audio_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Custom audio of a push comes from HTTP servers it may reach, within limits', rtmpreplaceaudiotest, suite: 'RTMP',
     timeout: 90)
streamnametest = executable('streamnametest', 'stream_name_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A stream name cannot leave its folder or change a command', streamnametest, suite: 'Util')
tsprivatereadinesstest = executable('tsprivatereadinesstest', 'ts_private_readiness_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Unknown private PIDs do not delay H264 AAC transport readiness', tsprivatereadinesstest, suite: 'TS')
tsptsdtswraptest = executable('tsptsdtswraptest', 'ts_pts_dts_wrap_unit.cpp', header_tgts, dependencies: libmist_dep)
test('A TS frame keeps its decode time and offset when its PTS wraps before its DTS', tsptsdtswraptest, suite: 'TS')

livepeersourcefixture = executable('livepeersourcefixture', 'livepeer_source_fixture.cpp', header_tgts, dependencies: libmist_dep)
if exec_tgts.has_key('MistProcLivepeer')
  test('Livepeer refuses transformed and unsupported sources before gateway contact', find_program('python3'),
       args: [files('livepeer_source_refusal_integration.py'), livepeersourcefixture, exec_tgts.get('MistProcLivepeer')],
       suite: 'Livepeer', timeout: 180, is_parallel: test_isolation)
endif

test('Non-AV build registers media fixtures without missing dependencies', find_program('python3'),
     args: [files('non_av_build_configure.py'), meson.project_source_root()], suite: 'Build', timeout: 90, is_parallel: test_isolation)
if host_machine.system() != 'windows' and ffmpeg_program.found() and ffprobe_program.found()
  test('Fragmented tx3g serves complete SRT and VTT cues over HTTP', find_program('python3'),
       args: [files('fragmented_subtitle_http_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutSubRip'], exec_tgts['MistInMP4'], exec_tgts['MistSession'], exec_tgts['MistUtilLog']],
       suite: 'MP4', timeout: 180, is_parallel: test_isolation)
endif
if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('HEVC source rotates a complete local ladder and thumbnails', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ROTATION_CASE': 'HEVC:90'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Platform Opus channel limit downmixes surround without upmixing mono', find_program('python3'),
       args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_AUDIO_MAX_CHANNELS': '2'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Corrupt video packets fail instead of stalling the decoder', find_program('python3'),
       args: [files('process_av_invaliddata_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 90, is_parallel: test_isolation)
endif

procspipeinheritance = executable('procspipeinheritance', 'procs_pipe_inheritance.cpp', header_tgts, dependencies: libmist_dep)
test('Process pipes do not leak into unrelated executables', procspipeinheritance, suite: 'Util', timeout: 15)

livepeerdrainsignaltest = executable('livepeerdrainsignaltest', ['livepeer_drain_signal_unit.cpp', input_cpp, output_http_cpp, output_ts_base_cpp, output_cpp, io_cpp], header_tgts, dependencies: libmist_dep)
test('SIGTERM interrupts Livepeer drain without a sink thread', livepeerdrainsignaltest, suite: 'Livepeer', timeout: 5)

cmaforientationtest = executable('cmaforientationtest', 'cmaf_orientation_unit.cpp', header_tgts, dependencies: libmist_dep)
test('CMAF init preserves rotation without mirrored matrices', cmaforientationtest, suite: 'CMAF')
if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('AC3 layout and sample-rate changes keep complete AAC recordings', find_program('python3'),
       args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: ['MIST_RUN_MEDIA_TESTS=1', 'MIST_AUDIO_FORMAT_CHANGE=1'],
       depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
endif

ebmlpredictortest = executable('ebmlpredictortest', 'ebml_predictor_timestamps.cpp', header_tgts, dependencies: libmist_dep)
test('Matroska B-frames retain a cadenced monotonic DTS and presentation spacing', ebmlpredictortest, suite: 'EBML')
if ffmpeg_program.found() and ffprobe_program.found()
  foreach rate : ['10', '30']
    foreach source_mode : ['bf3', 'no-restriction']
      test('RTMP TS preserves source offsets ' + rate + 'fps ' + source_mode, find_program('python3'),
           args: [files('rtmp_ts_offsets_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, rate, source_mode],
           depends: media_test_deps + [exec_tgts['MistOutRTMP'], exec_tgts['MistOutHTTPTS']], suite: 'Processing', timeout: 60, is_parallel: test_isolation)
    endforeach
  endforeach
  test('B-frame Matroska SDP output preserves RTP presentation time', find_program('python3'),
       args: [files('ebml_sdp_timestamps_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps + [exec_tgts['MistOutSDP']], suite: 'Processing', timeout: 60, is_parallel: test_isolation)
  foreach return_bframes : ['0', '3']
    test('Livepeer B-frame Matroska round trip retains source PTS bf=' + return_bframes, find_program('python3'),
         args: [files('livepeer_bframe_timing_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, return_bframes],
         depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
  foreach rate : ['5', '10']
    test('Livepeer Matroska segments keep the source frame rate ' + rate + 'fps', find_program('python3'),
         args: [files('livepeer_matroska_rate_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, rate],
         depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
  liveingestprobe = executable('liveingestprobe', 'live_ingest_probe.cpp', header_tgts, dependencies: libmist_dep)
  test('Live HEVC Matroska uses its declared TS reorder bound', find_program('python3'),
       args: [files('ebml_live_ts_clock_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, 'HEVC', liveingestprobe],
       depends: media_test_deps + [liveingestprobe, exec_tgts['MistOutHTTPTS'], exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  test('Adaptive live Matroska keeps one TS and HLS presentation clock', find_program('python3'),
       args: [files('ebml_live_ts_clock_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, 'H264', liveingestprobe],
       depends: media_test_deps + [liveingestprobe, exec_tgts['MistOutHTTPTS'], exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  test('Matroska B-frame TS output keeps DTS before presentation', find_program('python3'),
       args: [files('ebml_bframe_ts_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps + [exec_tgts['MistOutHTTPTS'], exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  test('Nonzero-origin Matroska MP4 recordings preserve A/V alignment', find_program('python3'),
       args: [files('ebml_bframe_timeline_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_TIMELINE_ORIGIN': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  foreach target : ['mp4', 'ts']
    test('Ranged ' + target + ' playback starts audio with the keyframe presentation', find_program('python3'),
         args: [files('ranged_playback_interval_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, target],
         depends: media_test_deps + [exec_tgts['MistOutHTTPTS']], suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
  foreach mode : ['hls', 'dtsc', 'live']
    test('A ranged MP4 of a live ' + mode + ' DVR ends promptly after its duration', find_program('python3'),
         args: [files('dvr_ranged_mp4_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, mode],
         depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInDTSC'], exec_tgts['MistOutDTSC']],
         suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  endforeach
  test('A simulated live recording keeps its source wall clock for unix-time cuts', find_program('python3'),
       args: [files('realtime_utc_anchor_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps + [exec_tgts['MistInHLS']], suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('A simulated live stream keeps one source while that source builds its header', find_program('python3'),
       args: [files('realtime_single_source_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps + [exec_tgts['MistInHLS']], suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('A reader that arrives while a growing DVR input stops for inactivity is served', find_program('python3'),
       args: [files('dvr_idle_reader_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistInHLS']], suite: 'Processing', timeout: 300, is_parallel: test_isolation)
  foreach trigger : ['ping', 'keyframe']
    test('A DTSC pull reset after a ' + trigger + ' it answers ends without replaying it', find_program('python3'),
         args: [files('dtsc_pull_reset_integration.py'), meson.project_build_root(), ffmpeg_program, trigger],
         depends: media_test_deps + [exec_tgts['MistInDTSC'], exec_tgts['MistOutDTSC']],
         suite: 'DTSC', timeout: 90, is_parallel: test_isolation)
  endforeach
  foreach codec : ['h264', 'hevc']
    test('Open-GOP ' + codec + ' MP4 clips start video at the keyframe in step with audio', find_program('python3'),
         args: [files('open_gop_mp4_edit_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, codec],
         depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  endforeach
  foreach container : ['mkv', 'mp4', 'ts']
    foreach target : ['mp4', 'ts', 'hls']
      test('B-frame ' + container + ' input keeps A/V alignment in ' + target + ' output', find_program('python3'),
           args: [files('av_sync_matrix_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, container, target],
           depends: media_test_deps + [exec_tgts['MistOutHTTPTS'], exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 100, is_parallel: test_isolation)
    endforeach
  endforeach
  foreach container : ['mkv', 'ts']
    foreach target : ['mp4', 'mkv', 'hls', 'cmaf']
      test('A ' + container + ' VOD with long outages keeps every sample at its source time in ' + target + ' output', find_program('python3'),
           args: [files('vod_long_gap_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, container, target],
           depends: media_test_deps + [exec_tgts['MistOutHTTPTS'], exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 180, is_parallel: test_isolation)
    endforeach
  endforeach
  # Runs with MIST_PREVIOUS_BUILD set to the build directory of a previous release; skipped without one.
  test('A live stream keeps its outages when binaries of two builds share its metadata', find_program('python3'),
       args: [files('part_layout_mixed_build_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps + [exec_tgts['MistOutRTMP']], suite: 'Processing', timeout: 600, is_parallel: test_isolation)
  test('MP4 input B-frame remux preserves pixels and A/V alignment', find_program('python3'),
       args: [files('ebml_bframe_timeline_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_TIMELINE_CONTAINER': 'mp4'}, depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  test('Matroska B-frame MP4 recordings preserve pixels and A/V alignment', find_program('python3'),
       args: [files('ebml_bframe_timeline_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 100, is_parallel: test_isolation)
endif

if ffmpeg_program.found() and get_option('WITH_AV')
  test('Processing admission reuses its paused source without a second read', find_program('python3'),
       args: [files('processing_probe_handoff_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  test('A single metadata boot exposes paused source health before admission', find_program('python3'),
       args: [files('processing_probe_stats_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 90, is_parallel: test_isolation)
endif

if host_machine.system() != 'windows' and get_option('WITH_AV') and ffmpeg_program.found()
  test('Actual live AV failures use growing restart backoff', find_program('python3'),
       args: [files('live_av_backoff_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutHTTP'),
                 exec_tgts.get('MistOutRTMP'), exec_tgts.get('MistProcAV'), exec_tgts.get('MistSession'),
                 exec_tgts.get('MistUtilLog'), exec_tgts.get('MistUtilNuke')],
       suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  test('A configured process that keeps exiting does not hold the recordings of its stream', find_program('python3'),
       args: [files('crashing_process_recording_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: [exec_tgts.get('MistController'), exec_tgts.get('MistInBuffer'), exec_tgts.get('MistOutHTTP'),
                 exec_tgts.get('MistOutHTTPTS'), exec_tgts.get('MistOutEBML'),
                 exec_tgts.get('MistOutHLS'), exec_tgts.get('MistOutMP4'), exec_tgts.get('MistOutRTMP'),
                 exec_tgts.get('MistProcThumbs'), exec_tgts.get('MistSession'), exec_tgts.get('MistUtilLog'),
                 exec_tgts.get('MistUtilNuke')],
       suite: 'Processing', timeout: 180, is_parallel: test_isolation)
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('MPEG4 container inputs retain Visual decoding and legacy avcC compatibility', find_program('python3'),
       args: [files('mpeg4_metadata_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('MPEG4 uploads decode a complete local ladder and thumbnails', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ROTATION_CASE': 'MPEG4:0'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('MPEG4 B-frames retain the full raw NV12 tail', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ROTATION_CASE': 'MPEG4:0', 'MIST_ROTATION_BFRAMES': '2', 'MIST_ROTATION_OUTPUT': 'NV12'},
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif

procspipecloexectest = executable('procspipecloexectest', 'procs_pipe_cloexec_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Processor pipes do not survive unrelated child execs', procspipecloexectest, suite: 'Util')
test('Processor pipes preserve child stdin when parent stdin is closed', procspipecloexectest, args: ['closed-stdin'], suite: 'Util', timeout: 15)
procssocketlisttest = executable('procssocketlisttest', 'procs_socket_list_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Spawned children close listed sockets without losing their pipes', procssocketlisttest, suite: 'Util', timeout: 15)
procslibrarypathtest = executable('procslibrarypathtest', 'procs_library_path_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Other programs start without the library directories of Mist', procslibrarypathtest, suite: 'Util', timeout: 15,
     is_parallel: test_isolation)
procserrortailtest = executable('procserrortailtest', 'procs_error_tail_unit.cpp', header_tgts, dependencies: libmist_dep)
test('The stderr of a source command is read without blocking it and its last lines are kept', procserrortailtest,
     suite: 'Util', timeout: 30)
test('Process pipe probe retries interrupted reads', procspipeinheritance, args: ['interrupt-read'], suite: 'Util', timeout: 15)

# Supplemental contract tests cover wire headers and decoder layout transitions.
ebmldecodetimestamptest = executable('ebmldecodetimestamptest', 'ebml_decode_timestamps_unit.cpp',
                                   header_tgts, dependencies: libmist_dep)
test('Reordered EBML frames retain PTS with monotonic nonnegative DTS', ebmldecodetimestamptest, suite: 'EBML')
ebmlreplayclocktest = executable('ebmlreplayclocktest', 'ebml_replay_clock_unit.cpp',
                                  header_tgts, dependencies: libmist_dep)
test('Matroska indexed clocks match full replay and mid-file seeks', ebmlreplayclocktest, suite: 'EBML')
if get_option('WITH_AV')
  avencodecalltest = executable('avencodecalltest', ['process_av_encode_call_unit.cpp', input_cpp, output_cpp, io_cpp], header_tgts,
                               dependencies: [libmist_dep, av_codec_map_dep])
  test('Actual AV encoder stops explicitly after failed hardware frame transfer', avencodecalltest, suite: 'AV')
  test('Actual AV source keeps a session stop received by another thread', avencodecalltest, args: ['session-stop'], suite: 'AV')
  test('Actual AV source classifies an external stop without a session stop', avencodecalltest, args: ['external-stop'], suite: 'AV')
  test('Actual AV source does not hide a decoder failure on stop', avencodecalltest, args: ['failure-then-stop'], suite: 'AV')
  test('Actual AV source keeps its session stop when it receives the signal', avencodecalltest, args: ['source-signal'], suite: 'AV')
  test('Actual AV source prefers a session stop over concurrent EOF', avencodecalltest, args: ['eof-then-stop'], suite: 'AV')
  avaudioformattest = executable('avaudioformattest', 'process_av_audio_format_unit.cpp', dependencies: av_libs)
  test('Audio resampler detects rate and equal-count speaker layout changes', avaudioformattest, suite: 'AV')
  test('MP3 rate changes retain the complete Opus timeline', find_program('python3'),
       args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_AUDIO_RATE_CHANGE': '1', 'MIST_ASAN': get_option('b_sanitize').contains('address') ? '1' : '0'},
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif
ac3decoderconfigtest = executable('ac3decoderconfigtest', 'ac3_decoder_config_unit.cpp', header_tgts, dependencies: libmist_dep)
test('EAC-3 decoder configurations retain all dependent substreams', ac3decoderconfigtest, suite: 'audio')
test('Non-muxed CMAF EAC-3 waits for a complete decoder configuration', cmaf_muxed_test, args: ['unready-single'], suite: 'CMAF')
test('Live republish startup polls count missing logs numerically', find_program('python3'),
     args: files('republish_log_count_unit.py'), suite: 'Build')


ebmlsubtitletest = executable('ebmlsubtitletest', 'ebml_subtitle_unit.cpp', header_tgts, dependencies: libmist_dep)
test('Matroska subtitle BlockGroups preserve cue duration', ebmlsubtitletest, suite: 'EBML')
if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Matroska recordings retain subtitle cues while WebM excludes them', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Late subtitles survive an AV ladder and thumbnail processing', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_SUBTITLE_PROCESSED': '1', 'MIST_SUBTITLE_LATE': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Sparse subtitles declare recording headers before a three minute first cue', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_SUBTITLE_PROCESSED': '1', 'MIST_SUBTITLE_SPARSE': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Default Matroska output does not select subtitles', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_SUBTITLE_DEFAULT': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('MP4 tx3g cue text and timing survive Matroska recording', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_SUBTITLE_CONTAINER': 'mp4'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Stored Matroska subtitles serve complete WebVTT over HTTP', find_program('python3'),
       args: [files('subtitle_roundtrip_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_SUBTITLE_HTTP': '1'}, depends: media_test_deps + [exec_tgts['MistOutHTTP'], exec_tgts['MistOutSubRip']],
       suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('An AV source cannot lead its input to local services', find_program('python3'),
       args: [files('input_av_source_address_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
endif

if have_libxml2
  soapdiscoveryownershiptest = executable('soapdiscoveryownershiptest', 'soap_discovery_ownership_unit.cpp', header_tgts,
                                         dependencies: [libmist_dep, onvif_lib_dep, libxml2])
  test('SOAP discovery releases temporary XML bodies', soapdiscoveryownershiptest, suite: 'SOAP')
endif

if exec_tgts.has_key('MistOutRTMP')
  test('Actual RTMP wildcard capabilities omit unwritable EAC-3', find_program('python3'),
       args: [files('rtmp_capability_integration.py'), exec_tgts.get('MistOutRTMP')], suite: 'RTMP')
endif
if ffmpeg_program.found()
  test('HLS defaults to AAC over EAC-3', find_program('python3'),
       args: [files('hls_audio_preference_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 100, is_parallel: test_isolation)
  if ffprobe_program.found()
    test('An RTMP viewer cannot have its audio parameter opened', find_program('python3'),
         args: [files('rtmp_audio_parameter_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         depends: media_test_deps + [exec_tgts['MistOutRTMP']], suite: 'RTMP', timeout: 300, is_parallel: test_isolation)
  endif
  test('Custom audio of an RTMP push holds only whole frames of its file', find_program('python3'),
       args: [files('rtmp_custom_audio_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutRTMP']], suite: 'RTMP', timeout: 600, is_parallel: test_isolation)
  test('A client cannot add lines to a trigger payload', find_program('python3'),
       args: [files('trigger_line_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutRTMP'], exec_tgts['MistOutMP4']], suite: 'Triggers', timeout: 180,
       is_parallel: test_isolation)
  test('The query of a trigger URL is sent unchanged and never logged', find_program('python3'),
       args: [files('trigger_url_secret_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutRTMP']], suite: 'Triggers', timeout: 180, is_parallel: test_isolation)
  test('A stream name adds nothing to the command of its source', find_program('python3'),
       args: [files('stream_command_name_integration.py'), meson.project_build_root()],
       depends: media_test_deps + [exec_tgts['MistInTS'], exec_tgts['MistOutMP4']], suite: 'Util', timeout: 90,
       is_parallel: test_isolation)
  if exec_tgts.has_key('MistOutTSSRT')
    test('The parameters of an SRT viewer name no files', find_program('python3'),
         args: [files('srt_viewer_parameter_integration.py'), meson.project_build_root(), ffmpeg_program],
         depends: media_test_deps + [exec_tgts['MistOutTSSRT']], suite: 'SRT', timeout: 180, is_parallel: test_isolation)
  endif
  push_address_deps = [exec_tgts['MistOutRTMP'], exec_tgts['MistOutCMAF']]
  if exec_tgts.has_key('MistOutTSSRT')
    push_address_deps += exec_tgts['MistOutTSSRT']
  endif
  test('A push with public_push_targets does not reach this host', find_program('python3'),
       args: [files('push_target_address_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + push_address_deps, env: host_network, suite: 'Processing', timeout: 300, is_parallel: false, priority: after_parallel)
  test('A source cannot lead its input to local services or files', find_program('python3'),
       args: [files('input_source_address_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistInHLS']], suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('An RTSP source is read over UDP when its server refuses TCP', find_program('python3'),
       args: [files('input_rtsp_transport_integration.py'), meson.project_build_root()],
       depends: media_test_deps + [exec_tgts['MistInRTSP']], suite: 'Inputs', timeout: 90, is_parallel: test_isolation)
  source_denied_deps = []
  foreach name : ['MistInHLS', 'MistInTS', 'MistInEBML', 'MistInRTSP', 'MistInDTSC', 'MistInTSSRT', 'MistInTSRIST', 'MistInAV']
    if exec_tgts.has_key(name)
      source_denied_deps += exec_tgts[name]
    endif
  endforeach
  test('No input connects to an address that source_denied_cidrs lists', find_program('python3'),
       args: [files('input_source_denied_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + source_denied_deps, suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  port_sharing_deps = [exec_tgts['MistController'], exec_tgts['MistInBuffer'], exec_tgts['MistInTS']]
  foreach name : ['MistInTSSRT', 'MistInTSRIST']
    if exec_tgts.has_key(name)
      port_sharing_deps += exec_tgts[name]
    endif
  endforeach
  test('Sources that open a port do not share it', find_program('python3'),
       args: [files('input_port_sharing_integration.py'), meson.project_build_root()],
       depends: port_sharing_deps, suite: 'Processing', timeout: 300, is_parallel: test_isolation)
  test('A live HLS pull survives a stream that gets no track', find_program('python3'),
       args: [files('hls_input_missing_track_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistInHLS']], suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('Inputs advertise the index version they write and rebuild an outdated index', find_program('python3'),
       args: [files('input_index_version_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistInTS'], exec_tgts['MistInMP4'], exec_tgts['MistInEBML']],
       suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Cancelling a seek to media that is not loaded stops its output', find_program('python3'),
       args: [files('index_boot_wait_integration.py'), meson.project_build_root(), ffmpeg_program, 'seek'],
       depends: media_test_deps + [exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('The first viewer waits for a slow index and leaving stops the wait', find_program('python3'),
       args: [files('index_boot_wait_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutHLS']], suite: 'Processing', timeout: 420, is_parallel: test_isolation)
  test('The first HLS viewer of a cold pulled replica gets a playlist', find_program('python3'),
       args: [files('hls_cold_replica_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutHLS'], exec_tgts['MistInDTSC'], exec_tgts['MistOutDTSC']],
       suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('Ending an idle HLS session closes the connection without an unrequested response', find_program('python3'),
       args: [files('hls_idle_session_end_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutHLS']], suite: 'HTTP', timeout: 120, is_parallel: test_isolation)
  if host_machine.system() == 'linux'
    # Preloaded into Mist's own programs, which may carry a sanitizer runtime of their own.
    clockhold_preload = shared_module('clockhold_preload', 'clock_hold_preload.cpp', cpp_args: '-fno-sanitize=all')
    test('Another viewer on a pooled HLS connection gets media after the last viewer\'s session ended',
         find_program('python3'),
         args: [files('hls_pooled_session_end_integration.py'), meson.project_build_root(), ffmpeg_program,
                clockhold_preload],
         depends: media_test_deps + [exec_tgts['MistOutHLS'], clockhold_preload], suite: 'HTTP', timeout: 120,
         is_parallel: test_isolation)
  endif
  test('An idle pooled HLS connection does not add billable viewing time', find_program('python3'),
       args: [files('hls_idle_accounting_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps + [exec_tgts['MistOutHLS']], suite: 'HTTP', timeout: 120, is_parallel: test_isolation)
  test('Each json_<stream>.js request on a kept-alive connection reports the live stream\'s current lastms, also after the stream restarted',
       find_program('python3'),
       args: [files('json_keepalive_lastms_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: exec_tgts.values(), suite: 'HTTP', timeout: 120, is_parallel: test_isolation)
  test('HLS and DASH playlists on kept-alive connections answer completely while a live stream restarts, and as a new connection does after it',
       find_program('python3'),
       args: [files('playlist_keepalive_restart_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: exec_tgts.values(), suite: 'HTTP', timeout: 150, is_parallel: test_isolation)
endif

if ffmpeg_program.found() and ffprobe_program.found()
  test('A VOD HLS segment held past the data timeout while indexing plays at its position', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'held'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistOutHTTPTS']], suite: 'Processing',
       timeout: 180, is_parallel: test_isolation)
  test('An unreadable VOD HLS segment leaves a gap without moving the other segments', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'skipped'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistOutHTTPTS']], suite: 'Processing',
       timeout: 120, is_parallel: test_isolation)
  test('A chunked VOD HLS segment cut off while indexing is downloaded again', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'chunked'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistOutHTTPTS']], suite: 'Processing',
       timeout: 180, is_parallel: test_isolation)
  test('A VOD HLS segment that fails while indexing stays a gap in playback', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'retried'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistOutHTTPTS']], suite: 'Processing',
       timeout: 180, is_parallel: test_isolation)
  test('A realtime HLS input continues past a segment that fails during playback', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'realtime'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInBuffer'], exec_tgts['MistOutHTTPTS']],
       suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  test('A realtime HLS input read with a duration stops after that duration', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'stopped'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInBuffer'], exec_tgts['MistOutHTTPTS']],
       suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  test('A realtime HLS input recorded to its end keeps every frame', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'recorded'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInBuffer'], exec_tgts['MistOutEBML']],
       suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  test('A processing stream of an HLS input recorded to its end keeps every frame', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'processed'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInBuffer'], exec_tgts['MistOutEBML']],
       suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  test('A processing stream of an HLS input with a long recording gap records to its end', find_program('python3'),
       args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'gapped'],
       depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistInBuffer'], exec_tgts['MistOutEBML']],
       suite: 'Processing', timeout: 300, is_parallel: test_isolation)
  if find_program('openssl', required: false).found()
    test('Encrypted VOD HLS segments without range requests decrypt from their first byte', find_program('python3'),
         args: [files('hls_vod_segment_failure_integration.py'), meson.project_build_root(), ffmpeg_program,
                ffprobe_program, 'encrypted'],
         depends: media_test_deps + [exec_tgts['MistInHLS'], exec_tgts['MistOutHTTPTS']], suite: 'Processing',
         timeout: 180, is_parallel: test_isolation)
  endif
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  foreach codec : ['MP2', 'MP3', 'AC3', 'EAC-3']
    test(codec + ' sources decode complete Opus output', find_program('python3'),
         args: [files('process_av_surround_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: {'MIST_AUDIO_CODEC': codec}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  endforeach
  test('MPEG2 sources decode a complete local ladder and thumbnails', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ROTATION_CASE': 'MPEG2:0', 'MIST_ROTATION_CONTAINER': 'mkv'}, depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif

test('MP4 B-frame offsets do not inflate sample durations', mp4unreadyaudiotest, args: ['bframe-duration'], suite: 'MP4')

if get_option('WITH_AV') and ffmpeg_program.found()
  test('Stable live AV runs reset their restart backoff', find_program('python3'),
       args: [files('live_av_backoff_integration.py'), meson.project_build_root(), ffmpeg_program],
       env: {'MIST_AV_BACKOFF_STABLE': '1'}, depends: media_test_deps, suite: 'Processing', timeout: 150, is_parallel: false, priority: after_parallel)
endif

# Fixtures use the API of their own controller without a login, and run their own scripts. Tests
# of those limits remove these variables again.
fixture_env = {'MIST_API_TRUST_LOCAL': '1', 'MIST_ALLOWED_COMMANDS': '*'}
if host_machine.system() != 'linux'
  add_test_setup('fixtures', env: fixture_env, is_default: true)
endif
if host_machine.system() == 'linux'
  isolation_wrapper = test_isolation ? [find_program('python3'), meson.current_source_dir() / 'isolated_test.py'] : []
  add_test_setup('owned_processes', exe_wrapper: isolation_wrapper + [find_program('python3'),
                                                                      meson.current_source_dir() / 'owned_process_guard.py'],
                 env: fixture_env, is_default: true)
  test('Process audit reaps adopted zombies while the test runs', python_program,
       args: files('process_guard_reap_test.py'), suite: 'Build', timeout: 10)
  test('Process audit bounds children that ignore stop signals', python_program,
       args: [files('process_guard_signal_test.py'), files('owned_process_guard.py')], suite: 'Build', timeout: 10)
  test('Detached Mist children fail the process audit', find_program('python3'),
       args: files('leaked_process_fixture.py'), should_fail: true, suite: 'Util', timeout: 15)
endif

if ffmpeg_program.found()
  test('Matroska VOD retains embedded planar raw tracks', find_program('python3'),
       args: [files('ebml_raw_passthrough_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'EBML', timeout: 60, is_parallel: test_isolation)
endif

if get_option('WITH_AV') and ffmpeg_program.found()
  avaudiosourcecalltest = executable('avaudiosourcecalltest', ['process_av_audio_call_unit.cpp', input_cpp, output_cpp, io_cpp], header_tgts,
                                   dependencies: [libmist_dep, av_codec_map_dep])
  test('Actual ProcAV resampler keeps changing EAC3 block sizes current before EOF', find_program('python3'),
       args: [files('process_av_audio_call_integration.py'), avaudiosourcecalltest, ffmpeg_program],
       suite: 'AV', timeout: 60)
endif

test('Fixture teardown preserves controller diagnostic logs', python_program,
     args: files('fixture_cleanup_log_test.py'), suite: 'Build', timeout: 30)
test('Metadata probe ownership includes sources that exited before the snapshot', python_program,
     args: files('processing_probe_ownership_unit.py'), suite: 'Processing', timeout: 30)

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  foreach codec : ['HEVC', 'MPEG2', 'MPEG4', 'MP2', 'MP3', 'AC3', 'EAC-3']
    test('Live ' + codec + ' sources decode complete local output', find_program('python3'),
         args: [files('process_av_live_codec_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program, codec],
         depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  endforeach
endif

sdpsignedclocktest = executable('sdpsignedclocktest', ['sdp_signed_timestamps_unit.cpp', '../src/output/output_sdp.cpp', output_http_cpp, output_cpp, io_cpp], header_tgts, dependencies: libmist_dep)
test('SDP sendNext retains negative presentation time in RTP', sdpsignedclocktest, suite: 'SDP')

test('MP4 edits retain presentation after a shorter decode preroll', mp4unreadyaudiotest, args: ['bframe-preroll-duration'], suite: 'MP4')
test('Limited MP4 header time grows linearly with its length', mp4unreadyaudiotest, args: ['long-header'], suite: 'MP4', is_parallel: false, priority: after_parallel)

if ffmpeg_program.found() and ffprobe_program.found()
  foreach stripped : ['0', '1']
    test('Progressive MP4 retains B-frame startup cadence strip=' + stripped, find_program('python3'),
         args: [files('ebml_bframe_timeline_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: {'MIST_TIMELINE_FPS': '30', 'MIST_TIMELINE_DURATION': '40', 'MIST_TIMELINE_STRIP': stripped == '1' ? '1' : ''},
         depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  endforeach
endif

if get_option('WITH_AV')
  avhardwareselectiontest = executable('avhardwareselectiontest', ['process_av_hardware_selection_unit.cpp', input_cpp, output_cpp, io_cpp], header_tgts,
                                       dependencies: [libmist_dep, av_codec_map_dep])
  foreach selection_mode : ['auto', 'hw', 'failed-open', 'encoder']
    test('Actual AV hardware selection and decoder pool ownership ' + selection_mode, avhardwareselectiontest,
         args: [selection_mode], suite: 'AV', timeout: 30, is_parallel: test_isolation)
  endforeach
endif

if get_option('WITH_AV')
  avhardwaretransformtest = executable('avhardwaretransformtest', 'process_av_hardware_transform.cpp', header_tgts, dependencies: [libmist_dep, av_libs])
  if get_option('AV_HARDWARE_TEST_DEVICE') != 'none'
    test('Real hardware video scales and downloads with orientation', avhardwaretransformtest,
         env: {'MIST_TEST_HW_DEVICE': get_option('AV_HARDWARE_TEST_DEVICE')}, suite: 'AV', timeout: 60)
  endif
endif

if get_option('WITH_AV')
  test('Actual AV hardware selection continues after runtime decoder failure', avhardwareselectiontest, args: ['runtime-failure'], suite: 'AV')
  test('Software AV1 encodes with SVT-AV1 when the build has it', avhardwareselectiontest, args: ['software-av1'], suite: 'AV')
endif

if get_option('WITH_AV') and get_option('AV_HARDWARE_TEST_DEVICE') != 'none' and ffmpeg_program.found() and ffprobe_program.found()
  test('Real hardware codecs process a local ladder and thumbnails', find_program('python3'),
       args: [files('process_av_hardware_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_TEST_HW_DEVICE': get_option('AV_HARDWARE_TEST_DEVICE')}, depends: media_test_deps, suite: 'Processing', timeout: 600, is_parallel: test_isolation)
endif

if get_option('WITH_AV')
  test('Actual AV hardware selection retries an encoder submission on software', avhardwareselectiontest, args: ['encoder-failure'], suite: 'AV')
endif

if get_option('WITH_AV')
  test('Actual AV encoder uploads CPU frames before CUDA submission', avencodecalltest, args: ['cpu-upload'], suite: 'AV')
endif

if get_option('WITH_AV')
  avencoderrejectiontest = executable('avencoderrejectiontest', ['process_av_encoder_rejection.cpp', input_cpp, output_cpp, io_cpp], header_tgts, dependencies: [libmist_dep, av_libs, av_codec_map_dep])
  if get_option('AV_HARDWARE_TEST_DEVICE') == 'cuda'
    test('Real NVIDIA encoder releases a rejected configuration', avencoderrejectiontest,
         env: {'MIST_TEST_HW_DEVICE': 'cuda'}, suite: 'AV', timeout: 60)
  endif
endif

if get_option('WITH_AV')
  avhardwarelifecycletest = executable('avhardwarelifecycletest', ['process_av_hardware_lifecycle.cpp', input_cpp, output_cpp, io_cpp], header_tgts, dependencies: [libmist_dep, av_libs, av_codec_map_dep])
  if get_option('AV_HARDWARE_TEST_DEVICE') != 'none'
    test('Real hardware decoder restarts release pools without losing frames', find_program('python3'),
         args: [files('process_av_hardware_lifecycle.py'), get_option('AV_HARDWARE_TEST_DEVICE'), meson.project_build_root(), ffmpeg_program],
         depends: [avhardwarelifecycletest], suite: 'AV', timeout: 500, is_parallel: test_isolation)
  endif
endif

if get_option('WITH_AV') and host_machine.system() == 'linux' and host_machine.cpu_family() == 'x86_64'
  test('Packaged Linux FFmpeg retains hardware codecs and filters', avcodecregistrytest, args: ['hardware-linux'], suite: 'AV')
endif

if host_machine.system() == 'linux'
  test('Process guard finishes before the Meson timeout kill deadline', find_program('python3'),
       args: [files('process_guard_deadline_test.py'), files('owned_process_guard.py')], suite: 'Build', timeout: 10)
  test('Fixture forced Mist input cleanup fails the test', find_program('python3'),
       args: files('fixture_forced_cleanup_test.py'), suite: 'Build', timeout: 15)
endif

if get_option('WITH_AV')
  thumbshardwareselectiontest = executable('thumbshardwareselectiontest', ['process_thumbs_hardware_selection.cpp', '../src/process/thumbnail_artifacts.cpp', '../src/process/thumbnail_pixels.cpp', input_cpp, output_cpp, io_cpp], header_tgts, dependencies: [libmist_dep, av_libs, av_codec_map_dep])
  test('Actual thumbnail hardware fallback is scoped to image geometry', thumbshardwareselectiontest, suite: 'AV')

  thumbnailpixelstest = executable('thumbnailpixelstest',
                                   files('thumbnail_pixels_unit.cpp', '../src/process/thumbnail_pixels.cpp'),
                                   dependencies: [av_libs])
  test('Thumbnail pixel conversion reads only the image', thumbnailpixelstest, suite: 'Processing')
endif

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('AV demux MPEG2 retains presentation after negative startup DTS', find_program('python3'),
       args: [files('process_av_rotation_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_ROTATION_CASE': 'MPEG2:0', 'MIST_ROTATION_CONTAINER': 'av', 'MIST_ROTATION_ACCEL': 'sw'},
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
endif

if get_option('WITH_AV')
  avaudiowriteerrortest = executable('avaudiowriteerrortest', ['process_av_audio_error_unit.cpp', input_cpp, output_cpp, io_cpp], header_tgts,
                                    dependencies: [libmist_dep, av_codec_map_dep])
  test('Actual AV audio FIFO failure reports its own error', avaudiowriteerrortest, suite: 'AV')
endif

test('Tests side by side share no ports, shared memory, processes or temporary files', find_program('python3'),
     args: [files('isolated_test_unit.py'), files('isolated_test.py')], suite: 'Build', timeout: 180)
test('A change selects the tests that use what is built from it', find_program('python3'),
     args: [files('affected_tests_unit.py'), files('../scripts/affected-tests.py')], suite: 'Build', timeout: 300)
test('Changed-line formatting preserves untouched boundaries and UTF8', find_program('python3'),
     args: [files('changed_line_format_unit.py'), files('../scripts/format-changed-lines.py')], suite: 'Build')

if get_option('WITH_AV') and ffmpeg_program.found() and ffprobe_program.found()
  test('Bounded recording never replays a stopped audio rendition tail', find_program('python3'),
       args: [files('stopped_audio_recording_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 90, is_parallel: test_isolation)
  test('Simulated live playback keeps GOPs larger than a live data page', find_program('python3'),
       args: [files('realtime_long_gop_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  test('Simulated live Matroska playback keeps GOPs larger than a live data page', find_program('python3'),
       args: [files('realtime_long_gop_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
       env: {'MIST_LONG_GOP_CONTAINER': 'mkv'}, depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  foreach name, env : {
    'Simulated live Matroska over HTTP keeps GOPs larger than a live data page': {'MIST_LONG_GOP_CONTAINER': 'mkv', 'MIST_LONG_GOP_HTTP': '1', 'MIST_LONG_GOP_AUDIO': '1'},
    'Simulated live transport streams over HTTP keep GOPs larger than a live data page': {'MIST_LONG_GOP_CONTAINER': 'ts', 'MIST_LONG_GOP_HTTP': '1', 'MIST_LONG_GOP_AUDIO': '1'},
    'A recording that misses a refused frame fails': {'MIST_LONG_GOP_CONTAINER': 'mkv', 'MIST_LONG_GOP_PIPE': '1'},
  }
    test(name, find_program('python3'),
         args: [files('realtime_long_gop_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program],
         env: env, depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  endforeach
  foreach name, mode : {
    'A processing recording survives a stop longer than the inactivity timeout': 'active',
    'An idle buffer that keeps being stopped still ends': 'idle',
    'A frozen processing recording that loses its session fails': 'frozen',
    'A processing recording that is told to stop ends cleanly': 'signal',
    'A processing recording whose session is told to stop ends cleanly': 'stop-sessions',
  }
    test(name, find_program('python3'),
         args: [files('buffer_pause_integration.py'), mode, meson.project_build_root(), ffmpeg_program, ffprobe_program],
         depends: media_test_deps, suite: 'Processing', timeout: 240, is_parallel: test_isolation)
  endforeach
  test('A processing recording fails with a reason for every refused frame', find_program('python3'),
       args: [files('processing_refused_frame_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  foreach name, mode : {
    'A complete processing recording ends cleanly': 'complete',
    'A processing recording whose rendition was killed fails': 'killed',
    'A processing recording whose rendition was stopped fails': 'stopped',
    'A processing recording whose rendition masks the source and was killed fails': 'masked',
  }
    test(name, find_program('python3'),
         args: [files('processing_track_cut_short_integration.py'), mode, meson.project_build_root(), ffmpeg_program,
                ffprobe_program],
         depends: media_test_deps, suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  endforeach
  test('A recording from the stream head keeps the AAC priming packet', find_program('python3'),
       args: [files('recording_priming_packet_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program],
       depends: media_test_deps, suite: 'Processing', timeout: 120, is_parallel: test_isolation)
  test('A Matroska recording declares the AAC codec delay', find_program('python3'),
       args: [files('recording_priming_packet_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'delay'],
       depends: media_test_deps, suite: 'EBML', timeout: 120, is_parallel: test_isolation)
  test('An MP4 recording skips the AAC priming in its edit list', find_program('python3'),
       args: [files('recording_priming_packet_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'mp4'],
       depends: media_test_deps, suite: 'MP4', timeout: 120, is_parallel: test_isolation)
  test('Matroska input keeps the AAC codec delay as the track priming', find_program('python3'),
       args: [files('recording_priming_packet_integration.py'), meson.project_build_root(), ffmpeg_program,
              ffprobe_program, 'mkv-input'],
       depends: media_test_deps, suite: 'EBML', timeout: 120, is_parallel: test_isolation)
endif

if host_machine.system() != 'windows'
  procreplacedeadlinetest = executable('procreplacedeadlinetest', 'process_replacement_deadline_unit.cpp', header_tgts, dependencies: libmist_dep)
  test('PROCESS_REPLACE bounds all handlers and blocked EXEC input together', procreplacedeadlinetest,
       args: [exec_tgts.get('MistUtilTrigger')], suite: 'Processing', timeout: 15, is_parallel: false, priority: after_parallel)
endif

if host_machine.system() != 'windows' and ffmpeg_program.found()
  test('Historical processing sessions retain their audience classification after disconnect', find_program('python3'),
       args: [files('controller_capacity_lifecycle_integration.py'), 'session-tag-history', exec_tgts['MistController'], ffmpeg_program],
       depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutRTMP'], exec_tgts['MistInBuffer'],
                 exec_tgts['MistOutEBML'], exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
       suite: 'Controller', timeout: 90, is_parallel: test_isolation)
  test('A stream that starts without its configuration page still has its configured tags', find_program('python3'),
       args: [files('stream_tags_without_page_integration.py'), exec_tgts['MistController'], ffmpeg_program],
       depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutRTMP'], exec_tgts['MistInBuffer'],
                 exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
       suite: 'Controller', timeout: 90, is_parallel: test_isolation)
  test('A stream started by stream key while its page is withdrawn does not run without its processes',
       find_program('python3'),
       args: [files('stream_key_withdrawn_page_integration.py'), exec_tgts['MistController'], ffmpeg_program],
       depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutRTMP'], exec_tgts['MistInBuffer'],
                 exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
       suite: 'Controller', timeout: 120, is_parallel: test_isolation)
  test('A plain live recording of a stream that lost frames finishes and reports them', find_program('python3'),
       args: [files('live_recording_refused_frame_integration.py'), meson.project_build_root(), ffmpeg_program],
       depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistInMP4'], exec_tgts['MistOutEBML'],
                 exec_tgts['MistInBuffer'], exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
       suite: 'Processing', timeout: 180, is_parallel: test_isolation)
  if host_machine.system() == 'linux' and exec_tgts.has_key('MistOutHLS')
    test('A file stream in 64 MiB of shared memory serves segments far apart without its input dying',
         find_program('python3'),
         args: [files('vod_page_shm_integration.py'), exec_tgts['MistController'], ffmpeg_program],
         depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutHLS'], exec_tgts['MistInMP4'],
                   exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
         suite: 'Processing', timeout: 420, is_parallel: test_isolation)
    if ffprobe_program.found() and exec_tgts.has_key('MistInEBML')
      test('Every HLS segment of a large Matroska file arrives with all frames of its length', find_program('python3'),
           args: [files('hls_vod_whole_segments_integration.py'), exec_tgts['MistController'], ffmpeg_program,
                  ffprobe_program],
           depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutHLS'],
                     exec_tgts['MistInEBML'], exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
           suite: 'Processing', timeout: 900, is_parallel: test_isolation)
    endif
    test('An HLS segment whose media cannot be loaded answers 503, not an empty 200', find_program('python3'),
         args: [files('hls_segment_unavailable_integration.py'), exec_tgts['MistController'], ffmpeg_program],
         depends: [exec_tgts['MistController'], exec_tgts['MistOutHTTP'], exec_tgts['MistOutHLS'], exec_tgts['MistInMP4'],
                   exec_tgts['MistSession'], exec_tgts['MistUtilNuke']],
         suite: 'HTTP', timeout: 180, is_parallel: test_isolation)
  endif
  if ffprobe_program.found()
    test('A VOD stream over HLS and DASH, in TS and in fMP4, plays every frame of every track to its end',
         find_program('python3'),
         args: [files('hls_vod_every_frame_integration.py'), meson.project_build_root(), ffmpeg_program],
         depends: exec_tgts.values(), suite: 'HTTP', timeout: 1200, is_parallel: test_isolation)
  endif
endif

if exec_tgts.has_key('MistOutHLS')
  hlsreadinessobjects = exec_tgts['MistOutHLS'].extract_objects(
    output_cpp, io_cpp, output_http_cpp, output_ts_base_cpp, output_hls_cpp)
  hlsreadinesstest = executable('hlsreadinesstest', 'segmented_output_readiness_unit.cpp', header_tgts,
    objects: hlsreadinessobjects, dependencies: libmist_dep, cpp_args: ['-DTS_BASECLASS=HTTPOutput'])
  test('HLS readiness follows selected codec tracks', hlsreadinesstest, suite: 'Processing')
  tsbatchtest = executable('tsbatchtest', 'ts_batch_unit.cpp', header_tgts,
    objects: hlsreadinessobjects, dependencies: libmist_dep, cpp_args: ['-DTS_BASECLASS=HTTPOutput'])
  test('A TS byte-stream output writes each media packet in one call', tsbatchtest, suite: 'HTTP', timeout: 15)
endif
if exec_tgts.has_key('MistOutCMAF')
  cmafreadinessobjects = exec_tgts['MistOutCMAF'].extract_objects(
    output_cpp, io_cpp, output_http_cpp, output_cmaf_cpp)
  cmafreadinesstest = executable('cmafreadinesstest', 'segmented_output_readiness_unit.cpp', header_tgts,
    objects: cmafreadinessobjects, dependencies: libmist_dep, cpp_args: ['-DMIST_READINESS_CMAF'])
  test('CMAF readiness follows selected codec tracks', cmafreadinesstest, suite: 'Processing')
endif

if exec_tgts.has_key('MistOutHLS')
  playbackunavailabletest = executable('playbackunavailabletest', 'playback_unavailable_http_unit.cpp', header_tgts,
    objects: hlsreadinessobjects, dependencies: libmist_dep, cpp_args: ['-DTS_BASECLASS=HTTPOutput'],
    include_directories: include_directories('../src/output'))
  test('Unavailable playback decisions return retryable HTTP 503', playbackunavailabletest, suite: 'HTTP', timeout: 15, is_parallel: test_isolation)
  test('Authoritative playback denials remain final HTTP refusals', playbackunavailabletest, args: ['deny'], suite: 'HTTP', timeout: 15, is_parallel: test_isolation)
  playbacksessiontest = executable('playbacksessiontest', 'playback_session_continuity_unit.cpp', header_tgts,
    objects: hlsreadinessobjects, dependencies: libmist_dep, cpp_args: ['-DTS_BASECLASS=HTTPOutput'],
    include_directories: include_directories('../src/output'))
  test('Admitted HLS sessions survive playback handler outages', playbacksessiontest, suite: 'HTTP', timeout: 30, is_parallel: test_isolation)
  test('Protocol-bound HLS sessions survive playback handler outages', playbacksessiontest, args: ['protocol-bound'], suite: 'HTTP', timeout: 30, is_parallel: test_isolation)
endif

if exec_tgts.has_key('MistOutEBML')
  ebmldeniedpushobjects = exec_tgts['MistOutEBML'].extract_objects(output_cpp, io_cpp, output_http_cpp, output_ebml_cpp)
  ebmldeniedpushtest = executable('ebmldeniedpushtest', 'ebml_push_denial_unit.cpp', header_tgts,
    objects: ebmldeniedpushobjects, dependencies: libmist_dep,
    include_directories: include_directories('../src/output'))
  test('Denied Matroska pushes stop before source admission', ebmldeniedpushtest, suite: 'HTTP', timeout: 15, is_parallel: test_isolation)
endif

bufferreadyobjects = inputbufferlifecycletest.extract_objects(
  files('../src/input/input.cpp', '../src/input/input_buffer.cpp', '../src/io.cpp'))
bufferreadytest = executable('bufferreadytest', 'input_buffer_serve_readiness_unit.cpp', header_tgts,
  objects: bufferreadyobjects, dependencies: libmist_dep,
  include_directories: include_directories('../src/input'))
test('Buffer publishes live metadata before accepting readers', bufferreadytest, suite: 'Processing')

if python_program.found()
  test('All output connectors omit publishing URLs from refusal logs', python_program,
       args: [meson.project_source_root() / 'test/push_refusal_logs.py'], suite: 'HTTP')
  test('Inputs and libraries log source URLs without credentials or tokens', python_program,
       args: [meson.project_source_root() / 'test/source_url_logs.py'], suite: 'HTTP')
endif

playback_format_cases = {
  'aac-rolling-range': ['MistOutAAC', 'MistInHLS'],
  'rolling-hls-tracks': ['MistInHLS'],
  'hds-rewrite': ['MistOutHDS', 'MistInMP4'],
  'mss-live': ['MistOutCMAF', 'MistOutSDP', 'MistOutRTMP', 'MistInBuffer'],
  'wav-track-selection': ['MistOutWAV', 'MistInEBML'],
  'dash-growing-dvr': ['MistOutCMAF', 'MistOutDTSC', 'MistInDTSC', 'MistInHLS'],
  'dash-vod-late-audio': ['MistOutCMAF', 'MistInEBML'],
  'ogg-vod': ['MistOutOGG', 'MistInEBML'],
  'ebml-vod-size': ['MistOutEBML', 'MistInEBML'],
  'content-types': ['MistOutEBML', 'MistOutCMAF', 'MistOutSDP', 'MistOutH264', 'MistInMP4'],
  'well-known': [],
  'no-flash-player': ['MistOutFLV', 'MistOutHDS', 'MistOutRTMP', 'MistInMP4'],
  'outputs-map': ['MistOutJPG', 'MistOutWSRaw', 'MistOutHTTPTS', 'MistOutRTMP', 'MistOutWebRTC'],
  'flac-vod': ['MistOutFLAC', 'MistInFLAC'],
  'cmaf-vod-av-offset': ['MistOutCMAF', 'MistInEBML'],
  'ogg-input': ['MistInOGG', 'MistInAV', 'MistOutEBML'],
  'flac-init-forms': ['MistInFLV', 'MistInFLAC', 'MistOutFLAC', 'MistOutRTMP'],
}
if host_machine.system() != 'windows' and ffmpeg_program.found() and ffprobe_program.found()
  if have_srt and exec_tgts.has_key('MistOutTSSRT') and run_command(ffprobe_program, '-hide_banner', '-protocols', check: true).stdout().split().contains('srt')
    playback_format_cases += {'srt-rolling-dvr': ['MistOutTSSRT', 'MistInHLS']}
    playback_format_cases += {'srt-viewer-session': ['MistOutTSSRT', 'MistInMP4']}
  endif
  foreach playback_case, playback_targets : playback_format_cases
    playback_deps = []
    foreach target : ['MistController', 'MistOutHTTP', 'MistSession', 'MistUtilLog', 'MistUtilNuke'] + playback_targets
      if exec_tgts.has_key(target)
        playback_deps += exec_tgts[target]
      endif
    endforeach
    test('Playback format ' + playback_case, find_program('python3'),
         args: [files('playback_formats_integration.py'), meson.project_build_root(), ffmpeg_program, ffprobe_program,
                playback_case],
         depends: playback_deps, suite: 'Playback', timeout: 180, is_parallel: test_isolation)
  endforeach
endif
