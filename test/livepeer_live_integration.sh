#!/bin/sh
# Livepeer on a live RTMP stream, against the loopback broadcaster stub.
# MIST_LIVEPEER_LIVE_MODE selects the case:
#   backpressure  the gateway stalls every response for 40 s, so the source
#                 waits on full upload slots for well over 30 s; the process
#                 keeps running (its session is not ended under it) and the
#                 rendition continues afterwards.
#   stop-stall    the process is stopped (SIGTERM) while the gateway stalls its
#                 uploads; it exits within seconds instead of waiting for the
#                 stalled responses.
#   restart       once the stream is older than 30 s (when the buffer checks
#                 its configuration only every 5 s), the process is killed
#                 three times; the buffer restarts it within 1.5 s every time.
#   kill-resume   the process is killed three times; each restart continues
#                 the same rendition track (same index, no LIVE_TRACK_LIST
#                 change), and an MKV viewer reading through the kills gets
#                 the rendition with gaps.
#   stall-kill    the gateway stalls for 42 s, then the stalled process is
#                 killed; the rendition track is kept while the process
#                 restarts and the restarted process continues it.
#   resolution    the process is killed and its restart gets renditions in
#                 another resolution; the restarted process replaces the
#                 rendition track explicitly and the buffer removes the old one
#                 at once.
#   live-end      the publisher leaves a non-resumable stream; the process plays
#                 out the buffer and exits, the buffer does not restart it and
#                 stops right after it (no 30 s inactivity wait, no SIGKILL).
#   live-end-resume
#                 the publisher leaves a resumable stream and the process is
#                 killed; the buffer does not restart it while the publisher is
#                 away, and a returning publisher gets its process and
#                 renditions back.
#   republish     the publisher of a resumable stream leaves and comes back within seconds; the
#                 buffer asks STREAM_PROCESS again and gets the same process with another job token
#                 (Foghorn signs one per publisher session), and the restarted process continues
#                 the same rendition track instead of adding a second one next to it.
#   late-segment  the gateway has no result for one segment within its live
#                 budget (segment duration plus one second); the process skips
#                 that segment and keeps running, and the rendition continues
#                 with the next segments.
#   slow-upload   the upload of segment 3 takes 2 s (as on a slow edge uplink) and the gateway,
#                 which times the segment's budget from the end of the upload, has no result
#                 when it answers the first upload 503; the process re-posts the segment
#                 within that budget and gets its result instead of skipping it.
#   gateway-down  the gateway has no result for any segment; the process skips
#                 segments until five consecutive ones missed their budget, then
#                 exits unrecoverably so the stream falls back.
#   session-setup the gateway's orchestrator takes 2.5 s to set the stream's session up, which
#                 a first segment cannot absorb within its live budget (segment duration plus
#                 one second, answered 500 ms early); the process posts the stream's first
#                 keyframe as a session warm-up before segment 0 is complete, so the setup
#                 starts then and segment 0 is transcoded within its budget.
#   session-setup-no-warmup
#                 against a gateway that refuses the warm-up, the orchestrator takes 3.5 s to
#                 set the session up, all within segment 0's budget. Segment 0 starts the
#                 session and carries the session setup allowance (segment duration plus three
#                 seconds), so it is transcoded instead of skipped; the next segments carry
#                 the steady budget (segment duration plus one second) and flow.
#   srt-first-segment
#                 the publisher pushes MPEG-TS over SRT, whose timestamps start near 1.4 s
#                 instead of 0; the process still numbers the first segment it sends 0 (the
#                 gateway's per-stream setup allowance and seq-0 handling key off it).
#                 MIST_LIVEPEER_TSSRT names the MistOutTSSRT connector.
#   stop-sessions the sessions of a resumable stream are stopped through the API
#                 while the publisher is live (as at a platform stream stop);
#                 the process exits by itself within seconds, and the buffer
#                 stops after its inactivity timeout without having to SIGKILL
#                 it.
set -eu

if [ "$#" -ne 9 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInBuffer MistOutRTMP MistProcLivepeer MistOutEBML MistUtilNuke broadcaster-stub" >&2
  exit 2
fi
if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the live Livepeer pipeline" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_buffer=$4
output_rtmp=$5
process_livepeer=$6
output_ebml=$7
util_nuke=$8
broadcaster_stub=$9
for program in "$ffmpeg" "$ffprobe" "$controller" "$input_buffer" "$output_rtmp" "$process_livepeer" "$output_ebml" \
  "$util_nuke" "$broadcaster_stub"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the publisher fixture" >&2
  exit 77
fi

mode=${MIST_LIVEPEER_LIVE_MODE:-backpressure}
case "$mode" in
  backpressure | stop-stall | restart | kill-resume | stall-kill | resolution | live-end | live-end-resume | republish | \
    late-segment | slow-upload | gateway-down | session-setup | session-setup-no-warmup) ;;
  srt-first-segment)
    if [ ! -x "${MIST_LIVEPEER_TSSRT:-}" ]; then
      echo "MIST_LIVEPEER_TSSRT does not name the MistOutTSSRT connector" >&2
      exit 77
    fi
    if ! "$ffmpeg" -hide_banner -protocols 2>/dev/null | grep -qx ' *srt'; then
      echo "ffmpeg lacks the SRT protocol required for the SRT publisher" >&2
      exit 77
    fi
    ;;
  stop-sessions)
    if ! command -v curl >/dev/null 2>&1; then
      echo "curl is required to stop the stream's sessions through the API" >&2
      exit 77
    fi
    ;;
  *)
    echo "unknown MIST_LIVEPEER_LIVE_MODE $mode" >&2
    exit 2
    ;;
esac

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-livepeer-live.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="lplive$$"
controller_pid=
publisher_pid=
stub_pid=
viewer_pid=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$status" -ne 0 ]; then
    echo "live Livepeer integration ($mode) failed; logs follow:" >&2
    for log in "$work"/*.log; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        grep -E 'Livepeer|track|Track|signal|process|Process|held|responded' "$log" | \
          grep -vE 'Type mismatch|Codec mismatch|bootmsoffset' | tail -80 >&2 || true
      fi
    done
    tail -n 3 "$work/track-lists" >&2 || true
  fi
  for pid in $viewer_pid $publisher_pid; do
    kill -TERM "$pid" >/dev/null 2>&1 || true
    wait "$pid" >/dev/null 2>&1 || true
  done
  if [ -n "$controller_pid" ]; then
    TMP="$ipc_root" MIST_CONTROL=1 "$util_nuke" "$stream" >/dev/null 2>&1 || true
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$stub_pid" ]; then
    kill -TERM "$stub_pid" >/dev/null 2>&1 || true
    wait "$stub_pid" >/dev/null 2>&1 || true
  fi
  TMP="$ipc_root" python3 "$(dirname "$0")/fixture_ipc.py" --logs "$work" --stream "$stream"
  if [ "${MIST_KEEP_TEST_ARTIFACTS:-}" = "1" ]; then
    echo "preserved test artifacts in $work" >&2
  else
    rm -rf -- "$work"
  fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

wait_for() {
  seconds=$1
  description=$2
  shift 2
  deadline=$(($(date +%s) + seconds))
  until "$@"; do
    if [ "$(date +%s)" -gt "$deadline" ]; then
      echo "timed out waiting for $description" >&2
      exit 1
    fi
    sleep 0.1
  done
}
logged() { grep -qE -- "$2" "$1" 2>/dev/null; }

hold_file="$work/hold"
no_result_file="$work/no-result"
alt_flag="$work/alternate"
alt_segment="$work/alternate.ts"
"$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=160x90:rate=25:duration=2 \
  -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g 50 -keyint_min 50 -bf 0 -f mpegts "$alt_segment"
api_port=$(python3 "$(dirname "$0")/test_ports.py" 4 $$)
rtmp_port=$((api_port + 1))
broadcaster_port=$((api_port + 2))
srt_port=$((api_port + 3))
session_setup_ms=
refuse_warmup=
slow_upload_ms=
case "$mode" in
  session-setup) session_setup_ms=2500 ;;
  session-setup-no-warmup) session_setup_ms=3500 refuse_warmup=1 ;;
  slow-upload) slow_upload_ms=2000 ;;
esac
LIVEPEER_STUB_SESSION_SETUP_MS="$session_setup_ms" LIVEPEER_STUB_REFUSE_WARMUP="$refuse_warmup" \
  LIVEPEER_STUB_SLOW_UPLOAD_MS="$slow_upload_ms" \
  LIVEPEER_STUB_HOLD_FILE="$hold_file" LIVEPEER_STUB_NO_RESULT_FILE="$no_result_file" LIVEPEER_STUB_ALT_FLAG="$alt_flag" LIVEPEER_STUB_ALT_FILE="$alt_segment" \
  "$broadcaster_stub" "$broadcaster_port" >"$work/broadcaster.log" 2>&1 &
stub_pid=$!
wait_for 10 "the loopback broadcaster" logged "$work/broadcaster.log" '^ready$'

track_lists="$work/track-lists"
handler="$work/track-list-handler.sh"
cat >"$handler" <<EOF
#!/bin/sh
printf 'LIST %s\n' "\$(tr '\n' ' ')" >>"$track_lists"
EOF
chmod +x "$handler"
: >"$track_lists"

config="$work/config.json"
resume_setting=
if [ "$mode" = live-end-resume ] || [ "$mode" = republish ]; then resume_setting=',"resume":1'; fi
# As configured on the platform: a resumable stream that ends 12 s after its last activity.
if [ "$mode" = stop-sessions ]; then resume_setting=',"resume":1,"inputtimeout":12'; fi
# A long configured budget keeps the stall cases from giving segments up; the late-segment cases
# use the live default, the segment duration plus one second.
deadline_setting=',"deadline_ms":120000'
case "$mode" in late-segment | slow-upload | gateway-down | session-setup | session-setup-no-warmup) deadline_setting= ;; esac
triggers="{\"LIVE_TRACK_LIST\":[{\"handler\":\"$handler\",\"sync\":false,\"streams\":[\"$stream\"]}]}"
resolves="$work/resolves"
: >"$resolves"
if [ "$mode" = republish ]; then
  # STREAM_PROCESS answers the configured process with a job token that differs per call.
  process_handler="$work/stream-process-handler.sh"
  cat >"$process_handler" <<EOF
#!/bin/sh
cat >/dev/null
echo resolved >>"$resolves"
printf '[{"process":"Livepeer","job_token":"session-%s","hardcoded_broadcasters":"http://127.0.0.1:$broadcaster_port","target_profiles":[{"name":"audit","bitrate":400000,"width":320,"height":180,"fps":25,"gop":"2.0"}],"deadline_ms":120000,"target_mask":3,"restart_type":"fixed"}]' "\$(wc -l <"$resolves" | tr -d ' ')"
EOF
  chmod +x "$process_handler"
  triggers="{\"LIVE_TRACK_LIST\":[{\"handler\":\"$handler\",\"sync\":false,\"streams\":[\"$stream\"]}],\"STREAM_PROCESS\":[{\"handler\":\"$process_handler\",\"sync\":true,\"streams\":[\"$stream\"]}]}"
fi
protocols="{\"connector\":\"RTMP\",\"interface\":\"127.0.0.1\",\"port\":$rtmp_port}"
if [ "$mode" = srt-first-segment ]; then
  protocols="$protocols,{\"connector\":\"TSSRT\",\"port\":$srt_port,\"acceptable\":2}"
fi
printf '%s\n' \
  "{\"account\":{\"test\":{\"password\":\"098f6bcd4621d373cade4e832627b4f6\"}},\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$api_port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[$protocols],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":$triggers,\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$stream\":{\"name\":\"$stream\",\"source\":\"push://\",\"debug\":4$resume_setting,\"processes\":[{\"process\":\"Livepeer\",\"hardcoded_broadcasters\":\"http://127.0.0.1:$broadcaster_port\",\"target_profiles\":[{\"name\":\"audit\",\"bitrate\":400000,\"width\":320,\"height\":180,\"fps\":25,\"gop\":\"2.0\"}]$deadline_setting,\"target_mask\":3,\"restart_type\":\"fixed\"}]}},\"variables\":null}" \
  >"$config"

TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!
wait_for 30 "the test controller and its RTMP connector" logged "$work/controller.log" 'Started connector'

start_publisher() {
  if [ "$mode" = srt-first-segment ]; then
    "$ffmpeg" -hide_banner -loglevel error -re \
      -f lavfi -i "testsrc2=size=320x180:rate=25:duration=400" \
      -f lavfi -i "sine=frequency=997:sample_rate=48000:duration=400" \
      -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g 50 -keyint_min 50 -bf 0 \
      -c:a aac -b:a 96k -f mpegts "srt://127.0.0.1:$srt_port?streamid=$stream" \
      >>"$work/publisher.log" 2>&1 &
    publisher_pid=$!
    return
  fi
  # The slow upload needs segments of a few MB, more than the sockets between process and stub
  # hold, so that the upload waits for the stub to read it.
  set -- -preset ultrafast
  if [ "$mode" = slow-upload ]; then set -- -vf noise=alls=60:allf=t -preset ultrafast -qp 18; fi
  "$ffmpeg" -hide_banner -loglevel error -re \
    -f lavfi -i "testsrc2=size=320x180:rate=25:duration=400" \
    -f lavfi -i "sine=frequency=997:sample_rate=48000:duration=400" \
    -c:v libx264 -pix_fmt yuv420p "$@" -g 50 -keyint_min 50 -bf 0 \
    -c:a aac -b:a 96k -f flv "rtmp://127.0.0.1:$rtmp_port/live/$stream" \
    >>"$work/publisher.log" 2>&1 &
  publisher_pid=$!
}
stop_publisher() {
  kill -TERM "$publisher_pid"
  wait "$publisher_pid" >/dev/null 2>&1 || true
  publisher_pid=
}
start_publisher
wait_for 20 "the stream to become active" logged "$work/controller.log" "Stream $stream became active"

livepeer_pid() { pgrep -f "MistProcLivepeer.*$stream" | head -n 1; }
running_livepeer() { [ -n "$(livepeer_pid)" ]; }
livepeer_restarted() { [ -n "$(livepeer_pid)" ] && [ "$(livepeer_pid)" != "$1" ]; }
started_livepeers() { grep -cE 'Started process [0-9]+: [^ ]*MistProcLivepeer' "$work/controller.log" || true; }
buffer_running() { pgrep -f "MistInBuffer.*$stream" >/dev/null; }
responses() { grep -c '^responded ' "$work/broadcaster.log" || true; }
responded_at_least() { [ "$(responses)" -ge "$1" ]; }
lists() { grep -c '^LIST ' "$track_lists" || true; }
# The rendition track's index: the publisher's tracks come first, so it is the highest index in
# the latest track list.
rendition_index() {
  tail -n 1 "$track_lists" | grep -oE '"idx":[0-9]+' | cut -d: -f2 | sort -n | tail -n 1
}
# kill_and_time <pid>: kills the Livepeer process and prints how long the buffer took to start
# its replacement, in ms.
kill_and_time() {
  began=$(date +%s%N)
  kill -KILL "$1"
  wait_for 20 "the Livepeer process to be restarted" livepeer_restarted "$1"
  echo $((($(date +%s%N) - began) / 1000000))
}

# Every Livepeer process that ended so far, stopped or at the end of its stream, reported a clean end.
livepeer_ended_clean() {
  unclean=$(grep -E 'MistProcLivepeer' "$work/controller.log" | grep -E 'Logging unclean exit reason|thread failed' || true)
  if [ -n "$unclean" ]; then
    echo "a Livepeer process reported an unclean end:" >&2
    printf '%s\n' "$unclean" >&2
    exit 1
  fi
}

wait_for 30 "the Livepeer process to start" running_livepeer
wait_for 60 "renditions to flow" responded_at_least 4
two_videos() { [ "$(tail -n 1 "$track_lists" | grep -o '"type":"video"' | wc -l)" -ge 2 ]; }
wait_for 20 "the rendition track in the track list" two_videos
sleep 2
rendition=$(rendition_index)

case "$mode" in
  backpressure)
    before=$(livepeer_pid)
    : >"$hold_file"
    sleep 40
    rm -f "$hold_file"
    count=$(responses)
    wait_for 30 "renditions to flow again after the stall" responded_at_least $((count + 3))
    if [ "$(livepeer_pid)" != "$before" ]; then
      echo "the Livepeer process (PID $before) did not survive 40 s of back-pressure" >&2
      exit 1
    fi
    if grep -E "MistProcLivepeer" "$work/controller.log" | grep -qE 'Received signal|Stopping Livepeer process'; then
      echo "the Livepeer process was signalled or stopped during back-pressure" >&2
      exit 1
    fi
    echo "backpressure: PID $before kept running through a 40 s gateway stall"
    ;;
  stop-stall)
    pid=$(livepeer_pid)
    : >"$hold_file"
    sleep 6
    began=$(date +%s)
    kill -TERM "$pid"
    gone() { ! kill -0 "$pid" 2>/dev/null; }
    wait_for 30 "the stopped Livepeer process to exit" gone
    took=$(($(date +%s) - began))
    rm -f "$hold_file"
    if [ "$took" -gt 5 ]; then
      echo "the stopped Livepeer process took ${took}s to exit while its uploads were stalled" >&2
      exit 1
    fi
    livepeer_ended_clean
    echo "stop-stall: the stopped process exited after ${took}s despite stalled uploads"
    ;;
  restart)
    sleep 30
    worst=0
    for kill_round in 1 2 3; do
      took=$(kill_and_time "$(livepeer_pid)")
      if [ "$took" -gt "$worst" ]; then worst=$took; fi
      sleep 2
    done
    if [ "$worst" -gt 1500 ]; then
      echo "the buffer restarted a killed Livepeer process only after ${worst} ms" >&2
      exit 1
    fi
    echo "restart: killed Livepeer processes were restarted within ${worst} ms"
    ;;
  kill-resume)
    viewer="$work/viewer.mkv"
    TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" "$viewer?video=all&audio=all" >"$work/viewer.log" 2>&1 &
    viewer_pid=$!
    sleep 6
    lists_before=$(lists)
    for kill_round in 1 2 3; do
      kill_and_time "$(livepeer_pid)" >/dev/null
      count=$(responses)
      wait_for 30 "renditions after restart $kill_round" responded_at_least $((count + 2))
      sleep 3
    done
    kill -TERM "$viewer_pid" >/dev/null 2>&1 || true
    wait "$viewer_pid" >/dev/null 2>&1 || true
    viewer_pid=
    if [ "$(lists)" -ne "$lists_before" ]; then
      echo "the track list changed across Livepeer restarts" >&2
      exit 1
    fi
    resumed=$(grep -cE "Resuming track $rendition \(output " "$work/controller.log" || true)
    if [ "$resumed" -lt 3 ]; then
      echo "the rendition track $rendition was resumed $resumed times over three restarts" >&2
      exit 1
    fi
    rendition_packets=$("$ffprobe" -v error -select_streams v:1 -count_packets -show_entries stream=nb_read_packets \
      -of default=nw=1:nk=1 "$viewer" 2>/dev/null || echo 0)
    gap=$("$ffprobe" -v error -select_streams v:1 -show_entries packet=pts_time -of csv=p=0 "$viewer" 2>/dev/null | \
      awk 'NR > 1 && $1 - prev > gap { gap = $1 - prev } { prev = $1 } END { printf "%.1f", gap }')
    if [ "${rendition_packets:-0}" -lt 100 ] || awk -v g="${gap:-0}" 'BEGIN { exit !(g < 1.0) }'; then
      echo "the viewer got ${rendition_packets:-0} rendition packets with a largest gap of ${gap:-0}s" >&2
      exit 1
    fi
    source_end=$("$ffprobe" -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 "$viewer" | tail -n 1)
    rendition_end=$("$ffprobe" -v error -select_streams v:1 -show_entries packet=pts_time -of csv=p=0 "$viewer" | tail -n 1)
    if awk -v s="$source_end" -v r="$rendition_end" 'BEGIN { exit !(r < s - 8) }'; then
      echo "the viewer's rendition ends at ${rendition_end}s, the source at ${source_end}s" >&2
      exit 1
    fi
    echo "kill-resume: track $rendition resumed three times; the viewer kept it (${rendition_packets} packets, largest gap ${gap}s)"
    ;;
  stall-kill)
    # The buffer erases a track its running producer has not updated for the idle timeout
    # (50 s); only a restarting producer's track is kept. The stall starts right after a
    # rendition arrived and lasts 42 s, so the stalled process is killed before that timeout even
    # when the last update came up to two segments before the stall.
    count=$(responses)
    wait_for 20 "a rendition before the stall" responded_at_least $((count + 1))
    : >"$hold_file"
    sleep 42
    kill_and_time "$(livepeer_pid)" >/dev/null
    rm -f "$hold_file"
    count=$(responses)
    wait_for 40 "renditions after the restart" responded_at_least $((count + 3))
    sleep 3
    if grep -qE "Erasing .*track $rendition " "$work/controller.log"; then
      echo "the stalled rendition track $rendition was erased while its process restarted" >&2
      exit 1
    fi
    if ! grep -qE "Resuming track $rendition \(output " "$work/controller.log"; then
      echo "the restarted process did not continue rendition track $rendition" >&2
      exit 1
    fi
    echo "stall-kill: track $rendition survived a 42 s stall and was resumed after the restart"
    ;;
  resolution)
    : >"$alt_flag"
    kill_and_time "$(livepeer_pid)" >/dev/null
    wait_for 40 "the replacement rendition" logged "$work/broadcaster.log" 'responded [0-9]+ alternate'
    wait_for 20 "the old rendition to be removed" logged "$work/controller.log" "Removing track $rendition: replaced by track"
    sleep 2
    if ! grep -qE "Replacing track $rendition \(output " "$work/controller.log"; then
      echo "the restarted process did not replace rendition track $rendition explicitly" >&2
      exit 1
    fi
    last=$(tail -n 1 "$track_lists")
    if printf '%s' "$last" | grep -qE "\"idx\":$rendition[,}]"; then
      echo "the replaced rendition track $rendition is still listed" >&2
      exit 1
    fi
    if ! printf '%s' "$last" | grep -q '"width":160'; then
      echo "the replacement rendition is not listed" >&2
      exit 1
    fi
    if grep -qE "Erasing .*track $rendition " "$work/controller.log"; then
      echo "the replaced track $rendition was left to the idle timeout" >&2
      exit 1
    fi
    echo "resolution: track $rendition was replaced explicitly when its restart changed resolution"
    ;;
  live-end)
    pid=$(livepeer_pid)
    started=$(started_livepeers)
    stop_publisher
    stopped_at=$(date +%s)
    gone() { ! kill -0 "$pid" 2>/dev/null; }
    wait_for 60 "the Livepeer process to finish the stream" gone
    buffer_gone() { ! buffer_running; }
    wait_for 90 "the buffer to stop" buffer_gone
    took=$(($(date +%s) - stopped_at))
    restarted=$(($(started_livepeers) - started))
    if [ "$restarted" -ne 0 ]; then
      echo "the buffer restarted the Livepeer process $restarted times after the publisher left" >&2
      exit 1
    fi
    if grep -q 'Sending SIGKILL' "$work/controller.log"; then
      echo "the stream's processes had to be killed when the stream ended" >&2
      exit 1
    fi
    # The process ends its read of the left publisher's tracks after its 25 s data wait; the
    # buffer stops right after it instead of waiting 30 s for a restarted process.
    if [ "$took" -gt 40 ]; then
      echo "the buffer stopped ${took}s after the publisher left" >&2
      exit 1
    fi
    livepeer_ended_clean
    echo "live-end: the buffer stopped ${took}s after the publisher left, without restarting its process"
    ;;
  live-end-resume)
    stop_publisher
    sleep 3
    pid=$(livepeer_pid)
    started=$(started_livepeers)
    kill -KILL "$pid"
    sleep 10
    restarted=$(($(started_livepeers) - started))
    if [ "$restarted" -ne 0 ]; then
      echo "the buffer restarted the Livepeer process $restarted times while the publisher was away" >&2
      exit 1
    fi
    if ! buffer_running; then
      echo "the resumable stream's buffer stopped while its publisher was away" >&2
      exit 1
    fi
    count=$(responses)
    start_publisher
    wait_for 30 "the Livepeer process for the returning publisher" running_livepeer
    wait_for 60 "renditions for the returning publisher" responded_at_least $((count + 3))
    echo "live-end-resume: no restart while the publisher was away; the returning publisher got its process back"
    ;;
  republish)
    first=$(livepeer_pid)
    stop_publisher
    sleep 3
    count=$(responses)
    start_publisher
    resolved_again() { [ "$(wc -l <"$resolves" | tr -d ' ')" -ge 2 ]; }
    wait_for 30 "STREAM_PROCESS for the returning publisher" resolved_again
    first_gone() { ! kill -0 "$first" 2>/dev/null; }
    wait_for 30 "the first session's Livepeer process to stop" first_gone
    wait_for 30 "the Livepeer process of the new session" running_livepeer
    wait_for 60 "renditions for the returning publisher" responded_at_least $((count + 3))
    sleep 3
    if ! grep -qE "Resuming track $rendition \(output " "$work/controller.log"; then
      echo "the new session's Livepeer process did not continue rendition track $rendition" >&2
      exit 1
    fi
    videos=$(tail -n 1 "$track_lists" | grep -o '"type":"video"' | wc -l | tr -d ' ')
    if [ "$videos" -ne 2 ]; then
      echo "the stream lists $videos video tracks after the republish; expected the source and one rendition" >&2
      exit 1
    fi
    livepeer_ended_clean
    echo "republish: the new session's Livepeer process continued rendition track $rendition"
    ;;
  late-segment)
    pid=$(livepeer_pid)
    : >"$no_result_file"
    wait_for 30 "a segment given up after its budget" logged "$work/controller.log" 'Skipping seg [0-9]+: no result within its'
    rm -f "$no_result_file"
    count=$(responses)
    wait_for 30 "renditions after the late segment" responded_at_least $((count + 3))
    if [ "$(livepeer_pid)" != "$pid" ]; then
      echo "the Livepeer process (PID $pid) did not survive a segment that missed its budget" >&2
      exit 1
    fi
    if grep -qE 'had no result for segment|exited with unrecoverable error' "$work/controller.log"; then
      echo "a segment that missed its budget stopped Livepeer" >&2
      exit 1
    fi
    skipped=$(grep -cE 'Skipping seg [0-9]+: no result within its' "$work/controller.log" || true)
    echo "late-segment: PID $pid skipped $skipped late segment(s) and kept transcoding"
    ;;
  slow-upload)
    wait_for 60 "the slow upload of segment 3" logged "$work/broadcaster.log" '^slowupload 3 '
    took=$(grep '^slowupload 3 ' "$work/broadcaster.log" | cut -d' ' -f3)
    if [ "$took" -lt 1500 ]; then
      echo "the upload of segment 3 took $took ms; the stub could not slow it down, so this proves nothing" >&2
      exit 1
    fi
    segment3_done() {
      logged "$work/broadcaster.log" '^responded 3$' || logged "$work/controller.log" 'Skipping seg 3: no result within its'
    }
    wait_for 15 "segment 3 to be given up or transcoded" segment3_done
    if grep -qE 'Skipping seg 3: no result within its' "$work/controller.log"; then
      echo "segment 3 was skipped although the gateway's budget, which starts after its $took ms upload, had not ended" >&2
      exit 1
    fi
    if ! grep -q '^lateresult 3$' "$work/broadcaster.log" || ! grep -q '^responded 3$' "$work/broadcaster.log"; then
      echo "segment 3 was not re-posted within the gateway's budget after its $took ms upload" >&2
      exit 1
    fi
    grep -E '^(deadline|slowupload|noresult|lateresult|responded) 3( |$)' "$work/broadcaster.log"
    grep -E 'seg 3[: ]' "$work/controller.log" || true
    echo "slow-upload: segment 3 took $took ms to upload and was re-posted and transcoded within its budget"
    ;;
  gateway-down)
    pid=$(livepeer_pid)
    : >"$no_result_file"
    gone() { ! kill -0 "$pid" 2>/dev/null; }
    wait_for 60 "the Livepeer process to give up on the gateway" gone
    rm -f "$no_result_file"
    skipped=$(grep -cE 'Skipping seg [0-9]+: no result within its' "$work/controller.log" || true)
    if [ "$skipped" -lt 4 ]; then
      echo "the Livepeer process skipped $skipped segments before giving up; expected four" >&2
      exit 1
    fi
    if ! grep -qE 'had no result for segment [0-9]+ within its [0-9]+ ms budget \([0-9]+ consecutive\)' "$work/controller.log"; then
      echo "the Livepeer process did not report the consecutive misses it gave up on" >&2
      exit 1
    fi
    wait_for 10 "the buffer to disable the failed process" logged "$work/controller.log" \
      "Process .Livepeer. \(PID $pid\) exited with unrecoverable error"
    echo "gateway-down: PID $pid skipped $skipped segments, then exited unrecoverably"
    ;;
  session-setup)
    first=$(grep -m 1 -E '^deadline ' "$work/broadcaster.log" | cut -d' ' -f2)
    if ! grep -qE '^warmup [0-9]+$' "$work/broadcaster.log"; then
      echo "the Livepeer process sent no session warm-up" >&2
      exit 1
    fi
    if [ "$(grep -m 1 -nE '^warmup ' "$work/broadcaster.log" | cut -d: -f1)" -gt \
      "$(grep -m 1 -nE '^deadline ' "$work/broadcaster.log" | cut -d: -f1)" ]; then
      echo "the session warm-up arrived after the first segment" >&2
      exit 1
    fi
    if grep -qE "^budgetmiss $first\$" "$work/broadcaster.log" || grep -qE "Skipping seg $first: no result within its" "$work/controller.log"; then
      echo "the first segment ($first) missed its budget despite the session warm-up" >&2
      exit 1
    fi
    if ! grep -qE "^responded $first\$" "$work/broadcaster.log"; then
      echo "the first segment ($first) was not transcoded" >&2
      exit 1
    fi
    if grep -qE '^budgetmiss ' "$work/broadcaster.log"; then
      echo "a segment missed its budget after the session warm-up" >&2
      exit 1
    fi
    echo "session-setup: the warm-up started the 2.5 s session setup before segment $first, which made its budget"
    ;;
  session-setup-no-warmup)
    first=$(grep -m 1 -E '^deadline ' "$work/broadcaster.log" | cut -d' ' -f2)
    if ! grep -qE '^warmup-refused ' "$work/broadcaster.log"; then
      echo "the Livepeer process sent no session warm-up for the gateway to refuse" >&2
      exit 1
    fi
    wait_for 20 "the first segment to be transcoded" logged "$work/broadcaster.log" "^responded $first\$"
    wait_for 20 "two more segments" logged "$work/broadcaster.log" "^responded $((first + 2))\$"
    if grep -qE '^budgetmiss ' "$work/broadcaster.log" || grep -qE 'Skipping seg [0-9]+: no result within its' "$work/controller.log"; then
      echo "a segment missed its budget although segment $first carried the session setup allowance" >&2
      exit 1
    fi
    first_extra=$(awk -v seg="$first" '$1 == "deadline" && $2 == seg { print $3 - $4; exit }' "$work/broadcaster.log")
    next_extra=$(awk -v seg="$((first + 1))" '$1 == "deadline" && $2 == seg { print $3 - $4; exit }' "$work/broadcaster.log")
    if [ "$first_extra" != 3000 ] || [ "$next_extra" != 1000 ]; then
      echo "segment $first carried its duration plus ${first_extra:-?} ms and segment $((first + 1)) plus ${next_extra:-?} ms; expected 3000 and 1000" >&2
      exit 1
    fi
    if ! running_livepeer; then
      echo "the Livepeer process did not keep running" >&2
      exit 1
    fi
    echo "session-setup-no-warmup: segment $first carried the session setup allowance and was transcoded after the 3.5 s setup"
    ;;
  srt-first-segment)
    first=$(grep -m 1 -E '^deadline ' "$work/broadcaster.log" | cut -d' ' -f2)
    if [ "$first" != 0 ]; then
      echo "the first segment sent for the SRT stream is segment ${first:-none}; expected segment 0" >&2
      exit 1
    fi
    for seg in 0 1 2; do
      if ! grep -qE "^responded $seg\$" "$work/broadcaster.log"; then
        echo "segment $seg of the SRT stream was not transcoded" >&2
        exit 1
      fi
    done
    echo "srt-first-segment: the SRT stream's segments were sent and transcoded from segment 0"
    ;;
  stop-sessions)
    pid=$(livepeer_pid)
    curl -s --max-time 5 "http://127.0.0.1:$api_port/api2" --data-urlencode "command={\"stop_sessions\":\"$stream\"}" \
      >/dev/null
    stopped_at=$(date +%s)
    gone() { ! kill -0 "$pid" 2>/dev/null; }
    wait_for 60 "the Livepeer process to exit" gone
    took=$(($(date +%s) - stopped_at))
    buffer_gone() { ! buffer_running; }
    wait_for 90 "the buffer to stop" buffer_gone
    if grep -q 'Sending SIGKILL' "$work/controller.log"; then
      echo "the Livepeer process had to be killed after its sessions were stopped" >&2
      exit 1
    fi
    if [ "$took" -gt 5 ]; then
      echo "the Livepeer process exited ${took}s after its sessions were stopped" >&2
      exit 1
    fi
    livepeer_ended_clean
    echo "stop-sessions: the Livepeer process exited ${took}s after its sessions were stopped, without SIGKILL"
    ;;
esac

# The publisher's tags arrive a few ms early all the time; shifting the boot offset for that is no
# warning (only a tag a second or more ahead of now is).
small_shifts=$(grep -E 'WARN: Shifting bootmsoffset by [0-9]+ms' "$work/controller.log" |
  sed -E 's/.*Shifting bootmsoffset by ([0-9]+)ms.*/\1/' | awk '$1 < 1000' | wc -l | tr -d ' ')
if [ "$small_shifts" -ne 0 ]; then
  echo "the RTMP input warned about $small_shifts boot offset shifts of less than a second" >&2
  exit 1
fi
