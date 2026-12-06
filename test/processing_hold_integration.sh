#!/bin/sh
# A process-controlled recording of a long source, fed at the unconstrained
# 32x ceiling (only an inconsequential Thumbs process runs), written through a
# sink that reads nothing until the buffer paused the feed for the stalled
# recording, then drains slower than the feed. However fast the host lets the
# feed ramp, the recording stalls right behind its header until the hold.
# The recording must still contain the whole source: the buffer may not evict
# keys the recorder has not written, and the feed has to wait for it.
set -eu

if [ "$#" -ne 10 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInMP4 MistInBuffer MistProcThumbs MistOutEBML MistUtilNuke timeout python3" >&2
  exit 2
fi
if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the processing buffer hold pipeline" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_mp4=$4
input_buffer=$5
process_thumbs=$6
output_ebml=$7
util_nuke=$8
timeout_program=$9
python=${10}
for program in "$ffmpeg" "$ffprobe" "$controller" "$input_mp4" "$input_buffer" "$process_thumbs" \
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

source_duration=${MIST_HOLD_SOURCE_DURATION:-180}
# Sink throughput as a multiple of the source bitrate: well below the 32x feed. Below 1 it is
# slower than real time, so the recorder keeps lagging even when node pressure holds the feed at 1x.
sink_speed=${MIST_HOLD_SINK_SPEED:-4}
# With MIST_HOLD_SINK_WAIT=1 the sink reads nothing until the buffer paused the feed for the
# stalled recording; with 0 it drains from the start.
sink_wait=${MIST_HOLD_SINK_WAIT:-1}
# Seconds the sink keeps reading nothing after the hold, with the recorder blocked writing to it.
# Longer than a session's inactivity timeout (15 s), it proves a recorder waiting on its sink is
# not ended as an inactive session.
sink_stall=${MIST_HOLD_SINK_STALL:-0}
# With MIST_HOLD_RECORD_THUMBS=1 the recording also carries the Thumbs sprite, preview and VTT
# tracks, and Thumbs is not restarted, as for a DVR chapter finalization: the recording only
# completes if Thumbs keeps reading through every feed pause. A sink slower than real time makes
# every pause last until the recorder caught up half the hold window, longer than a reader's
# 25 s data wait, while the recorder keeps moving and so keeps its hold.
record_thumbs=${MIST_HOLD_RECORD_THUMBS:-0}
thumbs_restart=fixed
recording_target=-
if [ "$record_thumbs" = "1" ]; then
  thumbs_restart=disabled
  recording_target='-?audio=all&video=H264,JPEG&meta=all'
fi
# The stream's buffer window (DVR) in ms, empty for the default. The feed resumes once the recorder
# is within half the hold threshold, which a short window makes shorter than the 5 s of media a
# reader otherwise goes between naming its key.
buffer_ms=${MIST_HOLD_BUFFER_MS:-}
stream_dvr=
if [ -n "$buffer_ms" ]; then
  stream_dvr=",\"DVR\":$buffer_ms"
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-processing-hold.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="prochold$$"
controller_pid=
input_pid=


cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$status" -ne 0 ]; then
    echo "processing hold integration failed; logs follow:" >&2
    for log in "$work"/*.log; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        grep -E 'Processing (rate|feed)|FAIL|WARN|evict|Waiting for processing' "$log" | tail -40 >&2 || true
        tail -40 "$log" >&2
      fi
    done
  fi
  if [ -n "$controller_pid" ]; then
    TMP="$ipc_root" MIST_CONTROL=1 "$util_nuke" "$stream" >/dev/null 2>&1 || true
  fi
  if [ -n "$input_pid" ]; then
    kill -TERM "$input_pid" >/dev/null 2>&1 || true
    wait "$input_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$controller_pid" ]; then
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

source_media="$work/source.mp4"
"$ffmpeg" -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=320x180:rate=25:duration="$source_duration" \
  -f lavfi -i sine=frequency=997:sample_rate=48000:duration="$source_duration" \
  -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v 400k -g 50 -keyint_min 50 -bf 0 -sc_threshold 0 \
  -c:a aac -b:a 96k -movflags +faststart "$source_media"
source_bytes=$(wc -c <"$source_media" | tr -d ' ')
sink_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$sink_speed" 'BEGIN { printf "%d", b / d * s }')

port=$("$python" "$(dirname "$0")/test_ports.py" 1 $$)
config="$work/config.json"
printf '%s\n' \
  "{\"account\":{\"test\":{\"password\":\"098f6bcd4621d373cade4e832627b4f6\"}},\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":null,\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$stream\":{\"name\":\"$stream\",\"source\":\"$source_media\",\"process_controlled_realtime\":true$stream_dvr,\"processes\":[{\"process\":\"Thumbs\",\"track_select\":\"video=H264\",\"inconsequential\":true,\"thumb_width\":80,\"thumb_height\":80,\"grid_cols\":3,\"grid_rows\":2,\"jpeg_quality\":80,\"interval\":2000,\"restart_type\":\"$thumbs_restart\"}]}},\"variables\":null}" \
  >"$config"

UDP_API=udp://127.0.0.1:0 TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!
ready=0
attempt=0
# Instrumented controller startup can exceed five seconds; keep a bounded 15-second wait.
while [ "$attempt" -lt 300 ]; do
  if grep -q 'Controller started' "$work/controller.log" 2>/dev/null; then ready=1; break; fi
  if ! kill -0 "$controller_pid" 2>/dev/null; then break; fi
  attempt=$((attempt + 1))
  sleep 0.05
done
if [ "$ready" -ne 1 ]; then
  echo "test controller did not become ready" >&2
  exit 1
fi

TMP="$ipc_root" MIST_CONTROL=1 "$input_mp4" --debug 4 -r -s "$stream" "$source_media" >"$work/input.log" 2>&1 &
input_pid=$!
started=0
attempt=0
while [ "$attempt" -lt 300 ]; do
  if grep -q 'Input started' "$work/input.log" 2>/dev/null; then started=1; break; fi
  if ! kill -0 "$input_pid" 2>/dev/null; then break; fi
  attempt=$((attempt + 1))
  sleep 0.05
done
if [ "$started" -ne 1 ]; then
  echo "canonical input did not become ready" >&2
  exit 1
fi

# The recording goes to stdout. Unless sink_wait is 0, the sink reads nothing until the buffer
# logs that it paused the feed for the recording (or 120 s passed, which fails the hold check
# below), and for sink_stall seconds after that. It then drains at sink_speed x the source
# bitrate, like an upload that cannot keep up with the 32x feed.
recording="$work/recording.mkv"
throttle="$work/throttle.py"
cat >"$throttle" <<'EOF'
import sys, time
dst, rate, log, stall, wait = sys.argv[1], int(sys.argv[2]), sys.argv[3], float(sys.argv[4]), sys.argv[5] == '1'
deadline = time.monotonic() + 120
while wait and time.monotonic() < deadline:
    with open(log, errors='replace') as f:
        if 'Processing feed paused: source leads the slowest reader' in f.read():
            break
    time.sleep(0.1)
time.sleep(stall)
with open(dst, 'wb') as o:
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
# Node CPU pressure holds the feed at 1x by design, so the recording may take as long as the
# source plays (or the sink takes to drain it, if slower), plus the sink's stall.
recording_timeout=$(awk -v d="$source_duration" -v s="$sink_speed" -v t="$sink_stall" \
  'BEGIN { printf "%d", (s < 1 ? d / s : d) + t + 120 }')
"$timeout_program" "$recording_timeout" env TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" -- "$recording_target" 2>"$work/output.log" | \
  "$python" "$throttle" "$recording" "$sink_rate" "$work/input.log" "$sink_stall" "$sink_wait" || true

if [ ! -s "$recording" ]; then
  echo "recording is empty" >&2
  exit 1
fi
if grep -E 'Data page .* was deleted|Timeout while waiting for requested key' \
  "$work/input.log" "$work/output.log"; then
  echo "processing readers lost source data" >&2
  exit 1
fi
# The buffer withholds data while it pauses the feed; a reader that gives up on it (Thumbs above
# all) ends its own tracks early.
if grep -h 'data wait timeout' "$work"/*.log; then
  echo "a processing reader gave up waiting for data the paused feed withheld" >&2
  exit 1
fi
if ! grep -q 'Processing feed paused: source leads the slowest reader' "$work/input.log"; then
  echo "slow sink never exercised the recording buffer hold" >&2
  exit 1
fi
source_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$source_media")
recorded=$("$ffprobe" -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 "$recording" | \
  awk 'NR == 1 { first = $1 } { last = $1; n++ } END { printf "%d %.3f %.3f", n, first, last }')
set -- $recorded
recorded_packets=$1
first_time=$2
last_time=$3
if [ "$recorded_packets" -ne "$source_packets" ]; then
  echo "recording holds $recorded_packets video packets ($first_time..$last_time s); source has $source_packets" >&2
  exit 1
fi
if [ "$record_thumbs" = "1" ]; then
  sprite_last=$("$ffprobe" -v error -select_streams v -show_entries stream=index,codec_name -of csv=p=0 "$recording" |
    awk -F, '$2 == "mjpeg" { print $1; exit }')
  if [ -z "$sprite_last" ]; then
    echo "the recording carries no Thumbs JPEG track" >&2
    exit 1
  fi
  sprite_last=$("$ffprobe" -v error -select_streams "$sprite_last" -show_entries packet=pts_time -of csv=p=0 \
    "$recording" | awk '{ last = $1 } END { printf "%d", last }')
  if [ "$sprite_last" -lt $((source_duration - 10)) ]; then
    echo "the Thumbs track in the recording ends at ${sprite_last} s of a ${source_duration} s source" >&2
    exit 1
  fi
fi
echo "processing recording kept all $recorded_packets video packets ($first_time..$last_time s) through a ${sink_speed}x sink stalled ${sink_stall} s"
