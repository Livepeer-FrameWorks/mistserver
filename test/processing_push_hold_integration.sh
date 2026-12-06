#!/bin/sh
# An RTMP push into a process-controlled stream, sent at 8x real time.
#
# MIST_PUSH_HOLD_MODE=held: a recording of the stream writes through a sink that reads nothing
# until the buffer paused the feed for it, then drains at 2x the source bitrate. The push has to
# wait for the recording: it may not end while the recording is further behind than the hold
# window, and the recording must still contain the whole source.
#
# MIST_PUSH_HOLD_MODE=unheld: only an inconsequential Thumbs process reads the stream, so nothing
# holds the feed and the push goes at its own pace.
set -eu

if [ "$#" -ne 10 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInBuffer MistOutRTMP MistProcThumbs MistOutEBML MistUtilNuke timeout python3" >&2
  exit 2
fi
if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the processing push hold pipeline" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_buffer=$4
output_rtmp=$5
process_thumbs=$6
output_ebml=$7
util_nuke=$8
timeout_program=$9
python=${10}
for program in "$ffmpeg" "$ffprobe" "$controller" "$input_buffer" "$output_rtmp" "$process_thumbs" \
  "$output_ebml" "$util_nuke" "$timeout_program" "$python"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the fixture" >&2
  exit 77
fi

mode=${MIST_PUSH_HOLD_MODE:-held}
source_duration=120
push_speed=8
sink_speed=2

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-processing-push-hold.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="pushhold$$"
controller_pid=
publisher_pid=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$status" -ne 0 ]; then
    echo "processing push hold integration failed; logs follow:" >&2
    for log in "$work"/*.log; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        grep -E 'Processing (rate|feed)|FAIL|WARN|evict|refused' "$log" | tail -40 >&2 || true
        tail -20 "$log" >&2
      fi
    done
  fi
  if [ -n "$publisher_pid" ]; then
    kill -TERM "$publisher_pid" >/dev/null 2>&1 || true
    wait "$publisher_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$controller_pid" ]; then
    TMP="$ipc_root" MIST_CONTROL=1 "$util_nuke" "$stream" >/dev/null 2>&1 || true
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  rm -rf -- "/tmp/mist_thumbs/$stream"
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

# wait_for <seconds> <what> <file> <text>: waits until the file contains the text.
wait_for() {
  attempt=0
  while [ "$attempt" -lt $(($1 * 20)) ]; do
    if grep -q "$4" "$3" 2>/dev/null; then return 0; fi
    attempt=$((attempt + 1))
    sleep 0.05
  done
  echo "timed out waiting for $2" >&2
  exit 1
}

source_media="$work/source.mp4"
"$ffmpeg" -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=320x180:rate=25:duration="$source_duration" \
  -f lavfi -i sine=frequency=997:sample_rate=48000:duration="$source_duration" \
  -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v 400k -g 50 -keyint_min 50 -bf 0 -sc_threshold 0 \
  -c:a aac -b:a 96k -movflags +faststart "$source_media"
source_bytes=$(wc -c <"$source_media" | tr -d ' ')
sink_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$sink_speed" 'BEGIN { printf "%d", b / d * s }')

api_port=$(python3 "$(dirname "$0")/test_ports.py" 2 $$)
rtmp_port=$((api_port + 1))
config="$work/config.json"
printf '%s\n' \
  "{\"account\":{\"test\":{\"password\":\"098f6bcd4621d373cade4e832627b4f6\"}},\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$api_port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[{\"connector\":\"RTMP\",\"interface\":\"127.0.0.1\",\"port\":$rtmp_port}],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":null,\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$stream\":{\"name\":\"$stream\",\"source\":\"push://\",\"process_controlled_realtime\":true,\"processes\":[{\"process\":\"Thumbs\",\"track_select\":\"video=H264\",\"inconsequential\":true,\"thumb_width\":80,\"thumb_height\":80,\"grid_cols\":3,\"grid_rows\":2,\"jpeg_quality\":80,\"interval\":2000,\"restart_type\":\"fixed\"}]}},\"variables\":null}" \
  >"$config"

UDP_API=udp://127.0.0.1:0 TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!
wait_for 30 "the test controller and its RTMP connector" "$work/controller.log" 'Started connector'

push_started=$(date +%s)
"$ffmpeg" -hide_banner -loglevel error -readrate "$push_speed" -i "$source_media" -c copy \
  -f flv "rtmp://127.0.0.1:$rtmp_port/live/$stream" >"$work/publisher.log" 2>&1 &
publisher_pid=$!
wait_for 20 "the stream to become active" "$work/controller.log" "Stream $stream became active"

if [ "$mode" = "unheld" ]; then
  # Nothing holds the feed: the push takes source_duration / push_speed seconds. Allow it twice
  # that, far less than a feed paused for any reader would take.
  limit=$((source_duration / push_speed * 2))
  waited=0
  while kill -0 "$publisher_pid" 2>/dev/null; do
    if [ "$waited" -ge $((limit * 10)) ]; then
      echo "the push without a holding reader still runs after ${limit}s; the feed stalled it" >&2
      exit 1
    fi
    waited=$((waited + 1))
    sleep 0.1
  done
  publisher_status=0
  wait "$publisher_pid" || publisher_status=$?
  publisher_pid=
  if [ "$publisher_status" -ne 0 ]; then
    echo "the push failed with status $publisher_status" >&2
    exit 1
  fi
  if grep -q 'Processing feed paused' "$work/controller.log"; then
    echo "the buffer paused a feed no consequential reader holds" >&2
    exit 1
  fi
  echo "a push no consequential reader holds ended after $(($(date +%s) - push_started))s at its own pace"
  exit 0
fi

# The sink reads nothing until the buffer logs that it paused the feed for the recording (or 60 s
# passed, which fails the hold check below), then drains at sink_speed x the source bitrate. It
# writes unbuffered, so the recording's size shows how far the sink got at any moment. The recording
# leaves out the RTMP metadata track: a recorder waiting at its live point counts as caught up.
recording="$work/recording.mkv"
throttle="$work/throttle.py"
cat >"$throttle" <<'EOF'
import sys, time
dst, rate, log = sys.argv[1], int(sys.argv[2]), sys.argv[3]
deadline = time.monotonic() + 60
while time.monotonic() < deadline:
    with open(log, errors='replace') as f:
        if 'Processing feed paused: source leads the slowest reader' in f.read():
            break
    time.sleep(0.1)
with open(dst, 'wb', buffering=0) as o:
    start = time.monotonic()
    n = 0
    while True:
        b = sys.stdin.buffer.read1(16384)
        if not b:
            break
        o.write(b)
        n += len(b)
        ahead = n / rate - (time.monotonic() - start)
        if ahead > 0:
            time.sleep(ahead)
EOF
recording_timeout=$((source_duration / sink_speed + 120))
("$timeout_program" "$recording_timeout" env TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" -- \
  "-?video=all&audio=all&meta=none" 2>"$work/output.log" | "$python" "$throttle" "$recording" "$sink_rate" "$work/controller.log" || true) &
recorder_pid=$!

publisher_status=0
wait "$publisher_pid" || publisher_status=$?
publisher_pid=
push_took=$(($(date +%s) - push_started))
recorded_at_push_end=0
if [ -f "$recording" ]; then recorded_at_push_end=$(wc -c <"$recording" | tr -d ' '); fi
wait "$recorder_pid" || true
if [ "$publisher_status" -ne 0 ]; then
  echo "the push failed with status $publisher_status" >&2
  exit 1
fi

if [ ! -s "$recording" ]; then
  echo "recording is empty" >&2
  exit 1
fi
if grep -hE 'Data page .* was deleted|Timeout while waiting for requested key|data wait timeout|refused' \
  "$work"/*.log; then
  echo "processing readers lost source data" >&2
  exit 1
fi
if ! grep -q 'Processing feed paused: source leads the slowest reader' "$work/controller.log"; then
  echo "slow sink never exercised the processing feed hold" >&2
  exit 1
fi
recorded_bytes=$(wc -c <"$recording" | tr -d ' ')
# The feed pauses once the source leads the recording by the hold threshold (under the 50 s buffer
# window), so when the push ends the recording is at most that far behind: past 50% of a 120 s
# source. A push that ignores the pause ends long before the sink got there.
recorded_percent=$((recorded_at_push_end * 100 / recorded_bytes))
if [ "$recorded_percent" -lt 50 ]; then
  echo "the push ended after ${push_took}s with the recording at ${recorded_percent}% of its size; the push ignored the feed pause" >&2
  exit 1
fi
source_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$source_media")
recorded_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$recording")
if [ "$recorded_packets" -ne "$source_packets" ]; then
  echo "recording holds $recorded_packets video packets; source has $source_packets" >&2
  exit 1
fi
echo "the push waited for the recording: it ended after ${push_took}s with the recording at ${recorded_percent}%, which kept all $recorded_packets video packets"
