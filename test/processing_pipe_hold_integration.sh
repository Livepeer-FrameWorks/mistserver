#!/bin/sh
# A live input that reads its source from a pipe, feeding a process-controlled stream: ffmpeg
# writes the source at 8x real time into that pipe.
#
# MIST_PIPE_HOLD_MODE=ts: a ts-exec: source read by MistInTS. A recording of the stream writes
# through a sink that reads nothing until the buffer paused the feed for it, then drains at the
# source bitrate. The input has to stop reading the pipe while the feed is paused, so ffmpeg blocks
# on it: the source may not end while the recording is further behind than the hold window, and the
# recording must still contain the whole source. Each pause outlasts the input's 20 s no-data and
# 15 s track-thread timeouts, which a held pipe must not trip. Thumbs has nothing to work on during
# a pause, so its tracks arrive late by it: that may not count as their jitter, which would keep
# their readers that far from the live point.
#
# MIST_PIPE_HOLD_MODE=mkv: as ts, with an mkv-exec: source read by MistInEBML, whose packets go
# through the generic live input loop.
#
# MIST_PIPE_HOLD_MODE=http-ts, http-mkv: as ts and mkv, with the source served over HTTP and pulled
# by MistInTS and MistInEBML. A TCP connection holds its sender like a pipe does: while the input
# leaves it unread, the server blocks on its full socket. Unlike a pipe writer, the server drops a
# connection that accepted no data for 25 s, as nginx (send_timeout), CloudFront and Mist's own
# outputs do after 15 to 60 s. A pause outlasts that, so the input holds the source for at most
# 20 s of each pause and drops what it reads after that: the server keeps sending the whole
# source, the input logs what it dropped, and the recording misses only that. While it drops, the
# input reads as fast as the server sends: a server left waiting on its full connection for
# seconds at a time starts the next hold with that much of its send timeout gone.
#
# MIST_PIPE_HOLD_MODE=http-mkv-unheld: as unheld, with the source served over HTTP and pulled by
# MistInEBML. A live HTTP source cannot be seeked in, so the input has to start a buffer and feed it.
#
# MIST_PIPE_HOLD_MODE=h264: as ts, with a video-only h264-exec: source of raw Annex B read by
# MistInH264. The input has to end at the end of its source with every frame recorded.
#
# MIST_PIPE_HOLD_MODE=unheld: as ts, but only an inconsequential Thumbs process reads the stream, so
# nothing holds the feed and the source goes at its own pace.
#
# MIST_PIPE_HOLD_MODE=h264-unheld: as unheld, with the h264-exec: source of h264.
#
# MIST_PIPE_HOLD_MODE=restart: as unheld, then the same input starts the stream again right after
# its source ended, as a retried processing job does. No consequential reader is left on the
# buffer the first source leaves playing out, so the new start must not be refused for it.
#
# MIST_PIPE_HOLD_MODE=ts-silent: a ts-exec: source at real time, with Thumbs attached, that goes
# silent for 25 s mid-stream and then goes on where it stopped. The silence outlasts the input's
# 15 s track-thread timeout. Thumbs had nothing to work on during the silence, so its tracks arrive
# late by it: that may not count as their jitter, which would keep their readers that far from the
# live point. The source tracks have nothing to buffer during the silence either: their track
# threads stop and start again with the source, and that restarts their jitter measurement.
#
# MIST_PIPE_HOLD_MODE=ts-silent-processing: as ts-silent, in a process-controlled stream. The silence
# is no end of the source, so Thumbs goes on with the source after it and writes sprite sheets up to
# its end. The source tracks are kept through the silence for their input, which buffers them
# through its own metadata; the silence counts as their jitter there no more than in a plain stream.
#
# MIST_PIPE_HOLD_MODE=ts-buffer-killed, mkv-buffer-killed: as ts and mkv, but the buffer is killed
# with SIGKILL during the first feed pause. That leaves its stream state page behind with the pause
# flag set, so the held input has to notice that the buffer is gone and stop.
set -eu

if [ "$#" -ne 13 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInTS MistInEBML MistInH264 MistInBuffer MistProcThumbs MistOutEBML MistUtilNuke timeout python3 metakeepawayprobe" >&2
  exit 2
fi
if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the processing pipe hold pipeline" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_ts=$4
input_ebml=$5
input_h264=$6
input_buffer=$7
process_thumbs=$8
output_ebml=$9
util_nuke=${10}
timeout_program=${11}
python=${12}
keepaway_probe=${13}
for program in "$ffmpeg" "$ffprobe" "$controller" "$input_ts" "$input_ebml" "$input_h264" "$input_buffer" "$process_thumbs" \
  "$output_ebml" "$util_nuke" "$timeout_program" "$python" "$keepaway_probe"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the fixture" >&2
  exit 77
fi

mode=${MIST_PIPE_HOLD_MODE:-ts}
source_duration=120
source_speed=8
sink_speed=1
source_streams="-c copy"
case "$mode" in
  ts | unheld | ts-buffer-killed | restart | ts-silent | ts-silent-processing)
    input=$input_ts
    scheme=ts-exec
    muxer=mpegts
    ;;
  mkv | mkv-buffer-killed)
    input=$input_ebml
    scheme=mkv-exec
    muxer=matroska
    ;;
  http-ts)
    input=$input_ts
    scheme=http-ts
    muxer=mpegts
    ;;
  http-mkv | http-mkv-unheld)
    input=$input_ebml
    scheme=http
    muxer=matroska
    ;;
  h264 | h264-unheld)
    input=$input_h264
    scheme=h264-exec
    muxer=h264
    source_streams="-map 0:v -c copy -bsf:v h264_mp4toannexb"
    ;;
  *)
    echo "unknown MIST_PIPE_HOLD_MODE $mode" >&2
    exit 2
    ;;
esac

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-processing-pipe-hold.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="pipehold$$"
controller_pid=
input_pid=
recorder_pid=
sampler_pid=
server_pid=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ -n "$sampler_pid" ]; then
    kill -TERM "$sampler_pid" >/dev/null 2>&1 || true
    wait "$sampler_pid" >/dev/null 2>&1 || true
  fi
  if [ "$status" -ne 0 ]; then
    echo "processing pipe hold integration failed; logs follow:" >&2
    for log in "$work"/*.log; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        grep -E 'Processing (rate|feed)|FAIL|WARN|evict|refused|timeout|no packets' "$log" | tail -40 >&2 || true
        tail -20 "$log" >&2
        # The input's hold and read lines are few, and show how far it read past a hold.
        grep -E 'Holding the source|One read of the source|Processing feed' "$log" | head -200 >&2 || true
      fi
    done
  fi
  if [ -n "$recorder_pid" ]; then
    # The recorder is a subshell running a pipeline: its programs outlive a signal to it alone.
    pkill -TERM -P "$recorder_pid" >/dev/null 2>&1 || true
    kill -TERM "$recorder_pid" >/dev/null 2>&1 || true
    wait "$recorder_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$input_pid" ]; then
    kill -TERM "$input_pid" >/dev/null 2>&1 || true
    wait "$input_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$server_pid" ]; then
    kill -TERM "$server_pid" >/dev/null 2>&1 || true
    wait "$server_pid" >/dev/null 2>&1 || true
  fi
  if [ -n "$controller_pid" ]; then
    TMP="$ipc_root" MIST_CONTROL=1 "$util_nuke" "$stream" >/dev/null 2>&1 || true
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  pkill -f "$work/source" >/dev/null 2>&1 || true
  pkill -f "$work/half" >/dev/null 2>&1 || true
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

# wait_input_exit <seconds> <what>: waits until the input process ended, failing with <what> if it
# still runs after that many seconds.
wait_input_exit() {
  waited=0
  while kill -0 "$input_pid" 2>/dev/null; do
    if [ "$waited" -ge $(($1 * 10)) ]; then
      echo "$2" >&2
      exit 1
    fi
    waited=$((waited + 1))
    sleep 0.1
  done
  wait "$input_pid" || true
  input_pid=
}

source_media="$work/source.mp4"
"$ffmpeg" -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=320x180:rate=25:duration="$source_duration" \
  -f lavfi -i sine=frequency=997:sample_rate=48000:duration="$source_duration" \
  -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v 400k -g 50 -keyint_min 50 -bf 0 -sc_threshold 0 \
  -c:a aac -b:a 96k -movflags +faststart "$source_media"
source_bytes=$(wc -c <"$source_media" | tr -d ' ')
sink_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$sink_speed" 'BEGIN { printf "%d", b / d * s }')
source_url="$scheme:$ffmpeg -hide_banner -loglevel error -nostdin -readrate $source_speed -i $source_media $source_streams -f $muxer pipe:1"
allowed_commands=$ffmpeg
always_on=false
# A recording joins the stream only once its buffer runs, and nothing holds the feed before it
# does: a source at several times real time outruns the buffer window meanwhile on a slow host. So
# the source goes at real time until the recorder joined, and at its own pace from then on.
gate=
case "$mode" in
  ts | mkv | h264 | ts-buffer-killed | mkv-buffer-killed | http-ts | http-mkv)
    gate="$work/recorder.joined"
    realtime_rate=$(awk -v b="$source_bytes" -v d="$source_duration" 'BEGIN { printf "%d", b / d }')
    cat >"$work/source.sh" <<EOF
#!/bin/sh
"$ffmpeg" -hide_banner -loglevel error -nostdin -readrate $source_speed -i "$source_media" $source_streams -f $muxer pipe:1 |
  "$python" -c '
import os, sys, time
gate, rate = sys.argv[1], int(sys.argv[2])
src, dst = sys.stdin.buffer, sys.stdout.buffer
start, sent = time.monotonic(), 0
while not os.path.exists(gate):
    ahead = sent / rate - (time.monotonic() - start)
    if ahead > 0:
        time.sleep(min(ahead, 0.05))
        continue
    data = src.read1(16384)
    if not data:
        sys.exit(0)
    dst.write(data)
    dst.flush()
    sent += len(data)
while True:
    data = src.read1(65536)
    if not data:
        break
    dst.write(data)
    dst.flush()
' "$gate" "$realtime_rate"
EOF
    chmod +x "$work/source.sh"
    source_url="$scheme:$work/source.sh"
    allowed_commands="$work/source.sh"
    ;;
esac
if [ "$mode" = "http-mkv-unheld" ]; then
  cat >"$work/source.sh" <<EOF
#!/bin/sh
exec "$ffmpeg" -hide_banner -loglevel error -nostdin -readrate $source_speed -i "$source_media" $source_streams -f $muxer pipe:1
EOF
  chmod +x "$work/source.sh"
fi
case "$mode" in
  http-*)
    # Serves the output of source.sh to each GET, without a length, so the response ends with the
    # source. A blocking send holds the source while the input does not read.
    cat >"$work/server.py" <<'SERVER'
import os, socket, subprocess, sys
port_file, script = sys.argv[1], sys.argv[2]
SEND_TIMEOUT = 25
server = socket.socket()
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind(('127.0.0.1', 0))
server.listen(4)
with open(port_file + '.tmp', 'w') as f:
    f.write(str(server.getsockname()[1]))
os.rename(port_file + '.tmp', port_file)
while True:
    conn, _ = server.accept()
    request = b''
    while b'\r\n\r\n' not in request:
        data = conn.recv(4096)
        if not data:
            break
        request += data
    sys.stderr.write('request: %s\n' % request.split(b'\r\n', 1)[0].decode(errors='replace'))
    sys.stderr.flush()
    conn.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n')
    if not request.startswith(b'GET '):
        conn.close()
        continue
    source = subprocess.Popen([script], stdout=subprocess.PIPE)
    sent = 0
    # Each send waits up to SEND_TIMEOUT for the reader to take some of the data, which makes it the
    # longest time between two writes that accepted data, as nginx's send_timeout. A sendall would
    # count the whole call instead: one that the reader took a part of before a pause would time
    # out sooner after the reader last took data.
    conn.settimeout(SEND_TIMEOUT)
    try:
        while True:
            data = memoryview(source.stdout.read1(65536))
            if not data:
                break
            while data:
                accepted = conn.send(data)
                data = data[accepted:]
                sent += accepted
    except OSError as error:
        source.kill()
        sys.stderr.write('the reader left after %d bytes: %s\n' % (sent, error))
    sys.stderr.write('sent %d bytes\n' % sent)
    sys.stderr.flush()
    conn.close()
    source.wait()
SERVER
    "$python" "$work/server.py" "$work/server.port" "$work/source.sh" 2>"$work/server.log" &
    server_pid=$!
    wait_for 10 "the source server" "$work/server.port" '[0-9]'
    extension=ts
    case "$mode" in http-mkv*) extension=mkv ;; esac
    source_url="$scheme://127.0.0.1:$(cat "$work/server.port")/source.$extension"
    ;;
esac
process_controlled=true
silence=25
case "$mode" in
  ts-silent*) silent_source=1 ;;
  *) silent_source= ;;
esac
if [ -n "$silent_source" ]; then
  # The source is the first and the second 20 s of the media at real time with the silence between,
  # with the timestamps of the media throughout.
  "$ffmpeg" -hide_banner -loglevel error -y -i "$source_media" -t 40 -c copy -f segment -segment_time 20 \
    -segment_format mpegts "$work/half%d.ts"
  cat >"$work/source.sh" <<EOF
#!/bin/sh
"$ffmpeg" -hide_banner -loglevel error -nostdin -readrate 1 -i "$work/half0.ts" -c copy -copyts -f mpegts pipe:1
echo silent >>"$work/source.state"
sleep $silence
echo resumed >>"$work/source.state"
"$ffmpeg" -hide_banner -loglevel error -nostdin -readrate 1 -i "$work/half1.ts" -c copy -copyts -f mpegts pipe:1
echo ended >>"$work/source.state"
EOF
  chmod +x "$work/source.sh"
  source_url="ts-exec:$work/source.sh"
  allowed_commands="$work/source.sh"
  # An input that is not always on stops after 20 s without data.
  always_on=true
  if [ "$mode" = "ts-silent" ]; then process_controlled=false; fi
  # The newest video time of the source, which Thumbs reaches once it covered the source to its end.
  source_end_ms=$("$ffprobe" -v error -select_streams v:0 -show_entries packet=pts_time -of csv=p=0 "$work/half1.ts" |
    awk '$1 * 1000 > max { max = $1 * 1000 } END { printf "%d", max }')
fi

api_port=$("$python" "$(dirname "$0")/test_ports.py" 1 $$)
config="$work/config.json"
printf '%s\n' \
  "{\"account\":{\"test\":{\"password\":\"098f6bcd4621d373cade4e832627b4f6\"}},\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$api_port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":null,\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$stream\":{\"name\":\"$stream\",\"source\":\"$source_url\",\"always_on\":$always_on,\"process_controlled_realtime\":$process_controlled,\"processes\":[{\"process\":\"Thumbs\",\"track_select\":\"video=H264\",\"inconsequential\":true,\"thumb_width\":80,\"thumb_height\":80,\"grid_cols\":3,\"grid_rows\":2,\"jpeg_quality\":80,\"interval\":2000,\"restart_type\":\"fixed\"}]}},\"variables\":null}" \
  >"$config"

UDP_API=udp://127.0.0.1:0 TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!
wait_for 30 "the test controller" "$work/controller.log" 'Controller started'

# The source command comes from configuration, so only a program MIST_ALLOWED_COMMANDS names runs.
source_started=$(date +%s)
TMP="$ipc_root" MIST_CONTROL=1 MIST_ALLOWED_COMMANDS="$allowed_commands" "$input" --debug 4 -s "$stream" "$source_url" \
  >"$work/input.log" 2>&1 &
input_pid=$!
# The buffer starts its processes once the source's tracks are valid. A recorder started before
# the buffer is up would start the configured source a second time.
wait_for 30 "the stream buffer to start its processes" "$work/input.log" 'Processing rate changed'

# Samples the keep-away (measured jitter) of every track twice a second: "index type codec source ms".
# A probe that opens the stream just after it ended waits for it to come back, so stopping the
# sampler stops its running probe too.
start_keepaway_sampler() {
  (
    probe_pid=
    trap 'if [ -n "$probe_pid" ]; then kill -KILL "$probe_pid" 2>/dev/null || true; fi; exit 0' TERM
    while :; do
      TMP="$ipc_root" "$keepaway_probe" "$stream" >>"$work/keepaway.txt" 2>/dev/null &
      probe_pid=$!
      wait "$probe_pid" || true
      probe_pid=
      sleep 0.5
    done
  ) &
  sampler_pid=$!
}

# highest_keepaway <derived|source>: the highest keep-away sampled on a track a process derived from
# another, or on a source track.
highest_keepaway() {
  awk -v want="$1" '($4 != "-") == (want == "derived") && $5 > max { max = $5 } END { print max + 0 }' \
    "$work/keepaway.txt" 2>/dev/null || echo 0
}

# newest_sprite_ms: the source time of the newest sprite sheet Thumbs wrote.
newest_sprite_ms() {
  sed -n 's/.*Buffered sprite sheet: [0-9]* bytes at \([0-9]*\)ms.*/\1/p' "$work/input.log" 2>/dev/null |
    awk '$1 > max { max = $1 } END { print max + 0 }'
}

if [ -n "$silent_source" ]; then
  start_keepaway_sampler
  wait_for 60 "the source to go silent" "$work/source.state" silent
  sprites_before=$(grep -c 'Buffered sprite sheet' "$work/input.log" || true)
  wait_for $((silence + 10)) "the source to resume" "$work/source.state" resumed
  wait_for 60 "the source to end" "$work/source.state" ended
  # Thumbs writes every 2 s; its sheets reach the last keyframe of the source (one every 2 s)
  # within a few seconds of its end.
  covered_from=$((source_end_ms - 3000))
  attempt=0
  while [ "$attempt" -lt 30 ]; do
    if [ "$(newest_sprite_ms)" -ge "$covered_from" ]; then break; fi
    attempt=$((attempt + 1))
    sleep 0.5
  done
  sleep 1
  kill -TERM "$sampler_pid" >/dev/null 2>&1 || true
  wait "$sampler_pid" >/dev/null 2>&1 || true
  sampler_pid=
  sprites_after=$(grep -c 'Buffered sprite sheet' "$work/input.log" || true)
  newest_sprite=$(newest_sprite_ms)
  thumbs_keepaway=$(highest_keepaway derived)
  source_keepaway=$(highest_keepaway source)
  echo "after ${silence}s of silence: Thumbs tracks' highest keep-away ${thumbs_keepaway}ms, source tracks'" \
    "${source_keepaway}ms; Thumbs wrote $((sprites_after - sprites_before)) sprite sheets after the silence began," \
    "the newest at ${newest_sprite}ms of a source ending at ${source_end_ms}ms" >&2
  if ! grep -q 'thread timeout' "$work/input.log"; then
    echo "the silence did not outlast the input's track-thread timeout" >&2
    exit 1
  fi
  if [ "$sprites_after" -le "$sprites_before" ]; then
    echo "Thumbs wrote nothing after the silence" >&2
    exit 1
  fi
  if [ "$mode" = "ts-silent-processing" ] && [ "$newest_sprite" -lt "$covered_from" ]; then
    echo "Thumbs stopped at ${newest_sprite}ms of a source that went on to ${source_end_ms}ms after its silence" >&2
    exit 1
  fi
  if [ "$thumbs_keepaway" -ge 5000 ]; then
    echo "the source's silence counted as jitter of the Thumbs tracks (keep-away up to ${thumbs_keepaway}ms)" >&2
    exit 1
  fi
  if [ "$source_keepaway" -ge 5000 ]; then
    echo "the source's silence counted as jitter of the source tracks (keep-away up to ${source_keepaway}ms)" >&2
    exit 1
  fi
  echo "Thumbs and source tracks stayed within ${thumbs_keepaway}ms and ${source_keepaway}ms of the live point" \
    "through ${silence}s of source silence; Thumbs wrote sprite sheets up to ${newest_sprite}ms"
  exit 0
fi

case "$mode" in
  unheld | h264-unheld | restart | http-mkv-unheld) unheld=1 ;;
  *) unheld= ;;
esac
if [ -n "$unheld" ]; then
  # Nothing holds the feed: the source takes source_duration / source_speed seconds. Allow it twice
  # that, far less than a feed paused for any reader would take.
  limit=$((source_duration / source_speed * 2))
  wait_input_exit "$limit" "the pipe input without a holding reader still runs after ${limit}s"
  if grep -q 'Processing feed paused' "$work/input.log"; then
    echo "the buffer paused a feed no consequential reader holds" >&2
    exit 1
  fi
  echo "a pipe input no consequential reader holds ended after $(($(date +%s) - source_started))s at its own pace"
  if [ "$mode" = "restart" ]; then
    restarted=$(date +%s)
    TMP="$ipc_root" MIST_CONTROL=1 MIST_ALLOWED_COMMANDS="$ffmpeg" "$input" --debug 4 -s "$stream" "$source_url" \
      >"$work/input2.log" 2>&1 &
    input_pid=$!
    # The new start runs its own buffer, which starts the processes once the tracks are valid.
    attempt=0
    while ! grep -q 'Processing rate changed' "$work/input2.log" 2>/dev/null; do
      if grep -q 'Stream already online' "$work/input2.log" 2>/dev/null; then
        echo "the new start was refused for the buffer the previous source left playing out" >&2
        exit 1
      fi
      if [ "$attempt" -ge 200 ]; then
        echo "the new start did not run the stream within 10s" >&2
        exit 1
      fi
      attempt=$((attempt + 1))
      sleep 0.05
    done
    echo "a new start right after the source ended ran the stream after $(($(date +%s) - restarted))s"
  fi
  exit 0
fi

# The sink reads nothing until the buffer logs that it paused the feed for the recording (or 60 s
# passed, which fails the hold check below), then drains at sink_speed x the source bitrate, after
# sink_stall more seconds. It writes unbuffered, so the recording's size shows how far the sink got
# at any moment.
recording="$work/recording.mkv"
throttle="$work/throttle.py"
cat >"$throttle" <<'EOF'
import sys, time
dst, rate, log, stall = sys.argv[1], int(sys.argv[2]), sys.argv[3], int(sys.argv[4])
deadline = time.monotonic() + 60
while time.monotonic() < deadline:
    with open(log, errors='replace') as f:
        if 'Processing feed paused: source leads the slowest reader' in f.read():
            break
    time.sleep(0.1)
time.sleep(stall)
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
# For an HTTP source the sink reads nothing for sink_stall seconds of the first pause as well, as a
# recording that finalizes a chapter does: a pause longer than the server waits for its reader.
sink_stall=0
case "$mode" in http-ts | http-mkv) sink_stall=45 ;; esac
recording_timeout=$((source_duration / sink_speed + 180 + sink_stall))
("$timeout_program" "$recording_timeout" env TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" -- - 2>"$work/output.log" | "$python" "$throttle" "$recording" "$sink_rate" "$work/input.log" "$sink_stall" || true) &
recorder_pid=$!
if [ -n "$gate" ]; then
  wait_for 60 "the recorder to join the stream" "$work/output.log" 'Recording will start at timestamp'
  : >"$gate"
fi

case "$mode" in
  *-buffer-killed)
    wait_for 60 "the first feed pause" "$work/input.log" 'Processing feed paused: source leads the slowest reader'
    buffer_pids=$(pgrep -f "MistInBuffer.*$stream" || true)
    if [ -z "$buffer_pids" ]; then
      echo "no buffer process found for $stream" >&2
      exit 1
    fi
    # shellcheck disable=SC2086 # one PID per word
    kill -KILL $buffer_pids
    killed_at=$(date +%s)
    # The input polls the pause every 10 ms, and closes its pipe so the source writer ends with it.
    wait_input_exit 2 "the held $scheme input still runs 2s after its buffer was killed during a feed pause"
    echo "the held $scheme input stopped $(($(date +%s) - killed_at))s after its buffer was killed during a feed pause"
    exit 0
    ;;
esac

start_keepaway_sampler

# A source that ends is read to its end within the recording's own time limit.
wait_input_exit "$recording_timeout" "the $scheme input still runs ${recording_timeout}s after it started"
source_took=$(($(date +%s) - source_started))
recorded_at_source_end=0
if [ -f "$recording" ]; then recorded_at_source_end=$(wc -c <"$recording" | tr -d ' '); fi
wait "$recorder_pid" || true
recorder_pid=
kill -TERM "$sampler_pid" >/dev/null 2>&1 || true
wait "$sampler_pid" >/dev/null 2>&1 || true
sampler_pid=
thumbs_keepaway=$(highest_keepaway derived)
# Every pause lasts longer than 5 s, so a jitter that large on a Thumbs track is a pause.
thumbs_jitter_raised=$(sed -n 's/.*MistProcThumbs.*Jitter increased from [0-9]* to \([0-9]*\) ms.*/\1/p' "$work/input.log" |
  awk '$1 >= 5000 { n++ } END { print n + 0 }')
echo "Thumbs tracks: highest keep-away ${thumbs_keepaway}ms; jitter raised past 5 s $thumbs_jitter_raised times" >&2

pauses=$(grep -c 'Processing feed paused: source leads the slowest reader' "$work/input.log" || true)
resumes=$(grep -c 'Processing feed resumed' "$work/input.log" || true)
recorded_bytes=0
recorded_packets=0
if [ -s "$recording" ]; then
  recorded_bytes=$(wc -c <"$recording" | tr -d ' ')
  recorded_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
    -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$recording")
fi
source_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$source_media")
recorded_percent=0
if [ "$recorded_bytes" -gt 0 ]; then recorded_percent=$((recorded_at_source_end * 100 / recorded_bytes)); fi
echo "the $scheme source ended after ${source_took}s with the recording at ${recorded_percent}% of its final size;" \
  "feed pauses: $pauses, resumes: $resumes; recording holds $recorded_packets of $source_packets video packets" >&2

if [ "$recorded_bytes" -eq 0 ]; then
  echo "recording is empty" >&2
  exit 1
fi
case "$mode" in
  http-*) limited_hold=1 ;;
  *) limited_hold= ;;
esac
if [ -n "$limited_hold" ]; then
  if grep -hE 'the reader left after [1-9][0-9]* bytes' "$work/server.log"; then
    echo "the server dropped the connection of an input that left it unread for its whole send timeout" >&2
    exit 1
  fi
  if ! grep -hE 'Dropped [0-9]+ frames, [0-9]+ ms of the source' "$work/input.log"; then
    echo "no feed pause outlasted the input's hold of an HTTP source" >&2
    exit 1
  fi
  # The server sends at source_speed x real time, and the input drops what it reads, so dropping
  # takes it through the source faster than real time.
  slow_drop=$(sed -n 's/.*Dropped [0-9]* frames, \([0-9]*\) ms of the source, in \([0-9]*\) ms of a feed pause.*/\1 \2/p' \
    "$work/input.log" | awk '$2 >= 5000 && $1 < $2 { print $1 "ms of the source in " $2 "ms"; exit }')
  if [ -n "$slow_drop" ]; then
    echo "the input dropped $slow_drop of a feed pause: it read its source slower than real time while dropping it" >&2
    exit 1
  fi
fi
if grep -hE 'Data page .* was deleted|Timeout while waiting for requested key|data wait timeout|refused|ended the recording before' \
  "$work"/*.log; then
  echo "processing readers lost source data" >&2
  exit 1
fi
if grep -hE 'no packets received for|thread timeout|no active threads' "$work/input.log"; then
  echo "a held pipe tripped an input inactivity timeout" >&2
  exit 1
fi
if [ "$pauses" -lt 1 ]; then
  echo "slow sink never exercised the processing feed hold" >&2
  exit 1
fi
# What the input dropped leaves a gap in the stream's time, which the source leads the recording by
# at the next pause; the checks below are about a source that loses nothing.
if [ -n "$limited_hold" ]; then
  echo "the $scheme input kept its connection through $pauses feed pauses; the recording holds $recorded_packets of" \
    "$source_packets video packets"
  exit 0
fi
# The input stops reading where the buffer pauses the feed, so each pause finds the source at most
# one read past the hold threshold. An input that reads what its writer fell behind on until the
# buffer's next scan of its readers (every 250 ms) leads by all of that.
overshoot=$(sed -n 's/.*Processing feed paused: source leads the slowest reader by \([0-9]*\)ms (hold at \([0-9]*\)ms).*/\1 \2/p' \
  "$work/input.log" | awk '$1 - $2 > 1000 { print $1 "ms over a hold at " $2 "ms"; exit }')
if [ -n "$overshoot" ]; then
  echo "the feed paused with the source leading the recording by $overshoot; the input read past the hold" >&2
  # A recording that joins late starts at the buffer head, up to the buffer window behind the source.
  sed -n 's/.*\(Recording will start at timestamp [^ ]*\).*/\1/p' "$work/output.log" >&2
  echo "$(grep -c 'Temporary failure resolving' "$work/input.log" || true) waits for the resolver in the input log" >&2
  exit 1
fi
# The feed pauses once the source leads the recording by the hold threshold (under the 50 s buffer
# window), so when the source ends the recording is at most that far behind: past 50% of a 120 s
# source. An input that reads on through the pause ends long before the sink got there.
if [ "$recorded_percent" -lt 50 ]; then
  echo "the pipe input read on through the feed pause" >&2
  exit 1
fi
if [ "$recorded_packets" -ne "$source_packets" ]; then
  echo "recording holds $recorded_packets video packets; source has $source_packets" >&2
  exit 1
fi
# Each pause lasts tens of seconds; Thumbs writes every 2 s of source when it has data.
if [ "$thumbs_jitter_raised" -ne 0 ] || [ "$thumbs_keepaway" -ge 5000 ]; then
  echo "a feed pause counted as jitter of the Thumbs tracks (keep-away up to ${thumbs_keepaway}ms)" >&2
  exit 1
fi
echo "the $scheme input waited for the recording through $pauses feed pauses and kept all $recorded_packets video packets"
