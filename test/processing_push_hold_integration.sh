#!/bin/sh
# An RTMP push into a process-controlled stream, sent at 8x real time.
#
# MIST_PUSH_HOLD_MODE=held: a recording of the stream writes through a sink that reads nothing
# until the buffer paused the feed for it, then drains at 2x the source bitrate. The push has to
# wait for the recording: Mist may not take in its end while the recording is further behind than
# the hold window, the feed may never lead the recording by more than that window, and the
# recording must still contain the whole source. The publisher itself ends early: its socket
# buffers and Mist's take what the feed did not, megabytes on Linux.
#
# MIST_PUSH_HOLD_MODE=tail: as held, but the publisher's socket send buffer holds the whole (small)
# source: it writes its tail and closes the connection while the feed is still paused. Mist reads
# that tail after the pause, and the recording must still contain the whole source.
#
# MIST_PUSH_HOLD_MODE=unheld: only an inconsequential Thumbs process reads the stream, so nothing
# holds the feed and the push goes at its own pace.
#
# The recording takes the default track selection, which includes the push's metadata track.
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
video_bitrate=400k
audio_bitrate=96k
publisher_buffer=
if [ "$mode" = "tail" ]; then
  video_bitrate=60k
  audio_bitrate=32k
  publisher_buffer="-send_buffer_size 4000000"
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-processing-push-hold.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="pushhold$$"
controller_pid=
publisher_pid=
recorder_pid=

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
  if [ -n "$recorder_pid" ]; then
    # The recorder is a subshell running a pipeline: its programs outlive a signal to it alone.
    pkill -TERM -P "$recorder_pid" >/dev/null 2>&1 || true
    kill -TERM "$recorder_pid" >/dev/null 2>&1 || true
    wait "$recorder_pid" >/dev/null 2>&1 || true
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
  -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v "$video_bitrate" -g 50 -keyint_min 50 -bf 0 -sc_threshold 0 \
  -c:a aac -b:a "$audio_bitrate" -movflags +faststart "$source_media"
source_bytes=$(wc -c <"$source_media" | tr -d ' ')
sink_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$sink_speed" 'BEGIN { printf "%d", b / d * s }')

api_port=$("$python" "$(dirname "$0")/test_ports.py" 2 $$)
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
  $publisher_buffer -f flv "rtmp://127.0.0.1:$rtmp_port/live/$stream" >"$work/publisher.log" 2>&1 &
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
# writes unbuffered, so the recording's size shows how far the sink got at any moment.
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
("$timeout_program" "$recording_timeout" env TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" -- - 2>"$work/output.log" | "$python" "$throttle" "$recording" "$sink_rate" "$work/controller.log" || true) &
recorder_pid=$!

publisher_status=0
wait "$publisher_pid" || publisher_status=$?
publisher_pid=
push_took=$(($(date +%s) - push_started))
pauses_at_push_end=$(grep -c 'Processing feed paused' "$work/controller.log" || true)
resumes_at_push_end=$(grep -c 'Processing feed resumed' "$work/controller.log" || true)
recorded_at_push_end=0
if [ -f "$recording" ]; then recorded_at_push_end=$(wc -c <"$recording" | tr -d ' '); fi
if [ "$mode" = "held" ]; then
  # The push ends for Mist once its RTMP connection read the deleteStream after the last frame;
  # what the recording holds then shows how far the feed led it at its end.
  while ! grep -q "MistOutRTMP:$stream .*Client handler shutting down" "$work/controller.log"; do
    if ! kill -0 "$recorder_pid" 2>/dev/null; then
      echo "the recording ended before Mist took in the end of the push" >&2
      exit 1
    fi
    if [ -f "$recording" ]; then recorded_at_push_end=$(wc -c <"$recording" | tr -d ' '); fi
    sleep 0.1
  done
  push_took=$(($(date +%s) - push_started))
fi
wait "$recorder_pid" || true
recorder_pid=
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
# The push stops reading where the buffer pauses the feed, so each pause finds the source at most
# one read past the hold threshold. A push that reads its sender's backlog until the buffer's next
# scan of its readers (every 250 ms) leads by whatever that backlog held.
overshoot=$(sed -n 's/.*Processing feed paused: source leads the slowest reader by \([0-9]*\)ms (hold at \([0-9]*\)ms).*/\1 \2/p' \
  "$work/controller.log" | awk '$1 - $2 > 1000 { print $1 "ms over a hold at " $2 "ms"; exit }')
if [ -n "$overshoot" ]; then
  echo "the feed paused with the source leading the recording by $overshoot; the push read past the hold" >&2
  exit 1
fi
recorded_bytes=$(wc -c <"$recording" | tr -d ' ')
# The feed pauses once the source leads the recording by the hold threshold (under the 50 s buffer
# window), so when Mist takes in the end of the push the recording is at most that far behind: past
# 50% of a 120 s source. A push that ignores the pause, or reads past it, ends long before the sink
# got there.
recorded_percent=$((recorded_at_push_end * 100 / recorded_bytes))
if [ "$mode" = "tail" ]; then
  # The socket buffers take the tail, so the push ends early by design here: it has to have ended
  # while the feed was paused for this mode to test anything.
  if [ "$pauses_at_push_end" -le "$resumes_at_push_end" ]; then
    echo "the push ended after ${push_took}s outside a feed pause; it never left its tail unread" >&2
    exit 1
  fi
elif [ "$recorded_percent" -lt 50 ]; then
  echo "the push ended after ${push_took}s with the recording at ${recorded_percent}% of its size; the push ignored the feed pause" >&2
  exit 1
fi
source_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$source_media")
recorded_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$recording")
if [ "$recorded_packets" -ne "$source_packets" ]; then
  echo "recording holds $recorded_packets video packets; source has $source_packets" >&2
  # Name the stretches of source time the recording misses, in recording time (it starts at 0).
  "$ffprobe" -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 "$source_media" >"$work/source.pts"
  "$ffprobe" -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 "$recording" >"$work/recording.pts"
  "$python" - "$work/source.pts" "$work/recording.pts" >&2 <<'EOF'
import sys
src = sorted(round(float(x), 2) for x in open(sys.argv[1]) if x.strip())
rec = sorted(round(float(x), 2) for x in open(sys.argv[2]) if x.strip())
base = src[0] - rec[0]
have = set(round(t + base, 2) for t in rec)
missing = [t for t in src if t not in have]
runs = []
for t in missing:
    if runs and t - runs[-1][1] <= 0.05:
        runs[-1][1] = t
    else:
        runs.append([t, t])
print("recording spans %.2f..%.2f s, source %.2f..%.2f s" % (rec[0], rec[-1], src[0], src[-1]))
print("missing source frames: " +", ".join("%.2f..%.2f s" % (a, b) for a, b in runs))
EOF
  exit 1
fi
echo "the push waited for the recording: it ended after ${push_took}s with the recording at ${recorded_percent}%, which kept all $recorded_packets video packets"
