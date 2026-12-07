#!/bin/sh
# A DTSC push into a process-controlled stream whose recording writes through a sink that reads
# nothing until the buffer paused the feed for it, then drains at 2x the source bitrate.
#
# The pusher replays what MistOutDTSC sends for the source, at 16x real time, through a socket send
# buffer that, with the receiving one, holds the whole source. Once the feed is paused it writes the
# rest with pings before it, after a tenth and half of it, and at its end, each after a second
# without data, as a Mist pusher pings when it had nothing to send for a second. It then reads the
# replies it has, and closes the connection while the feed is still paused. Mist reads that tail
# after the pause. A reply to a ping then resets the connection: the receiver's kernel drops its
# unread data (Linux), or the pusher's kernel drops what it did not send yet (macOS). More of the
# rest follows the early pings than the receiving socket buffers, so either loses data. The
# recording must still contain the whole source, and no pause may find the source further past the
# hold threshold than about a read.
#
# By default MistOutDTSC sends a file track by track, so the audio it sends trails the video by tens
# of seconds, and the push reaches the end of the video long before the end of the audio.
# MIST_DTSC_PUSH_SYNC=1 captures the push in sync mode instead, which interleaves the tracks by time.
# MIST_DTSC_PUSH_SMALL_FRAMES=1 pushes one video track at 100 kb/s with a keyframe every 2 s, so a
# single read of the connection holds most of a GOP; each pause must then find the source within
# 100 ms of the hold threshold.
set -eu

if [ "$#" -ne 11 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInMP4 MistInBuffer MistOutDTSC MistProcThumbs MistOutEBML MistUtilNuke timeout python3" >&2
  exit 2
fi
if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the processing DTSC push hold pipeline" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_mp4=$4
input_buffer=$5
output_dtsc=$6
process_thumbs=$7
output_ebml=$8
util_nuke=$9
timeout_program=${10}
python=${11}
for program in "$ffmpeg" "$ffprobe" "$controller" "$input_mp4" "$input_buffer" "$output_dtsc" "$process_thumbs" \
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

source_duration=120
push_speed=16
# MistOutDTSC takes any value of --syncmode, 0 too, as sync mode.
sync_mode=0
if [ "${MIST_DTSC_PUSH_SYNC:-}" = "1" ]; then sync_mode=1; fi
sink_speed=2

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-processing-dtsc-push-hold.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="dtschold$$"
source_stream="dtscsrc$$"
controller_pid=
pusher_pid=
recorder_pid=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$status" -ne 0 ]; then
    echo "processing DTSC push hold integration failed; logs follow:" >&2
    for log in "$work"/*.log; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        grep -E 'Processing (rate|feed)|FAIL|WARN|evict|refused|reset' "$log" | tail -40 >&2 || true
        tail -20 "$log" >&2
      fi
    done
  fi
  if [ -n "$pusher_pid" ]; then
    kill -TERM "$pusher_pid" >/dev/null 2>&1 || true
    wait "$pusher_pid" >/dev/null 2>&1 || true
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
if [ "${MIST_DTSC_PUSH_SMALL_FRAMES:-0}" = 1 ]; then
  "$ffmpeg" -hide_banner -loglevel error -y \
    -f lavfi -i testsrc2=size=320x180:rate=25:duration="$source_duration" \
    -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v 100k -maxrate 100k -bufsize 200k -g 50 -keyint_min 50 \
    -bf 0 -sc_threshold 0 -an -movflags +faststart "$source_media"
  max_overshoot=100
else
  "$ffmpeg" -hide_banner -loglevel error -y \
    -f lavfi -i testsrc2=size=320x180:rate=25:duration="$source_duration" \
    -f lavfi -i sine=frequency=997:sample_rate=48000:duration="$source_duration" \
    -c:v libx264 -pix_fmt yuv420p -preset veryfast -b:v 1000k -g 50 -keyint_min 50 -bf 0 -sc_threshold 0 \
    -c:a aac -b:a 32k -movflags +faststart "$source_media"
  max_overshoot=1000
fi
source_bytes=$(wc -c <"$source_media" | tr -d ' ')
sink_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$sink_speed" 'BEGIN { printf "%d", b / d * s }')

api_port=$("$python" "$(dirname "$0")/test_ports.py" 2 $$)
dtsc_port=$((api_port + 1))
config="$work/config.json"
printf '%s\n' \
  "{\"account\":{\"test\":{\"password\":\"098f6bcd4621d373cade4e832627b4f6\"}},\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$api_port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[{\"connector\":\"DTSC\",\"interface\":\"127.0.0.1\",\"port\":$dtsc_port}],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":null,\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$source_stream\":{\"name\":\"$source_stream\",\"source\":\"$source_media\"},\"$stream\":{\"name\":\"$stream\",\"source\":\"push://\",\"process_controlled_realtime\":true,\"processes\":[{\"process\":\"Thumbs\",\"track_select\":\"video=H264\",\"inconsequential\":true,\"thumb_width\":80,\"thumb_height\":80,\"grid_cols\":3,\"grid_rows\":2,\"jpeg_quality\":80,\"interval\":2000,\"restart_type\":\"fixed\"}]}},\"variables\":null}" \
  >"$config"

UDP_API=udp://127.0.0.1:0 TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!
wait_for 30 "the test controller and its DTSC connector" "$work/controller.log" 'Started connector'

# What a Mist pusher sends for this source: its push command, the header and every packet.
capture="$work/push.dtsc"
if [ "$sync_mode" = "1" ]; then
  "$timeout_program" 120 env TMP="$ipc_root" MIST_CONTROL=1 "$output_dtsc" -s "$source_stream" --syncmode 1 \
    --pushurl "dtsc://127.0.0.1/$stream" -- - >"$capture" 2>"$work/capture.log"
else
  "$timeout_program" 120 env TMP="$ipc_root" MIST_CONTROL=1 "$output_dtsc" -s "$source_stream" \
    --pushurl "dtsc://127.0.0.1/$stream" -- - >"$capture" 2>"$work/capture.log"
fi
if [ ! -s "$capture" ]; then
  echo "capturing the DTSC push of the source failed" >&2
  exit 1
fi
# A sync push says so in its push command. A slow pusher can send a ping command before it, so
# the check reads the first command that is a push.
push_command_sync=$("$python" -c '
import struct, sys
data = open(sys.argv[1], "rb").read()
offset = 0
while offset + 8 <= len(data):
    size = struct.unpack(">I", data[offset + 4:offset + 8])[0]
    unit = data[offset + 8:offset + 8 + size]
    if data[offset:offset + 4] == b"DTCM" and b"\x00\x03cmd\x02\x00\x00\x00\x04push" in unit:
        print(1 if b"\x00\x04sync" in unit else 0)
        break
    offset += 8 + size
else:
    print("none")
' "$capture")
if [ "$push_command_sync" != "$sync_mode" ]; then
  echo "the captured push command does not match sync mode $sync_mode" >&2
  exit 1
fi

pusher="$work/pusher.py"
cat >"$pusher" <<'EOF'
import os, socket, struct, sys, time
capture, port, rate, log = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
data = open(capture, 'rb').read()
units = []
pos = 0
while pos + 8 <= len(data):
    size = struct.unpack('>I', data[pos + 4:pos + 8])[0]
    unit = data[pos:pos + 8 + size]
    if unit[:4] == b'DTSC':
        # The capture's header describes the whole file: a vod flag and track ends at its last
        # frame, behind which a live receiver drops every packet. Push it as a live source does.
        unit = unit.replace(b'\x00\x03vod', b'\x00\x03xxx')
        for key in (b'\x00\x07firstms\x01', b'\x00\x06lastms\x01'):
            at = unit.find(key)
            while at != -1:
                start = at + len(key)
                unit = unit[:start] + bytes(8) + unit[start + 8:]
                at = unit.find(key, start)
    units.append(unit)
    pos += 8 + size
ping_body = b'\xe0\x00\x03cmd\x02\x00\x00\x00\x04ping\x00\x00\xee'
ping = b'DTCM' + struct.pack('>I', len(ping_body)) + ping_body

def paused():
    with open(log, errors='replace') as f:
        text = f.read()
    return text.count('Processing feed paused') > text.count('Processing feed resumed')

s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8000000)
s.connect(('127.0.0.1', port))
s.setblocking(True)

def drain():
    s.setblocking(False)
    try:
        while s.recv(65536):
            pass
    except BlockingIOError:
        pass
    s.setblocking(True)

# The push command and header first; a ping then has to be answered, or the pings below test nothing.
i = 0
while units[i][:4] != b'DTP2':
    s.sendall(units[i])
    i += 1
s.sendall(ping)
replies = b''
s.settimeout(10)
while b'Pong!' not in replies:
    chunk = s.recv(65536)
    if not chunk:
        break
    replies += chunk
s.settimeout(None)
if b'Pong!' not in replies:
    print('the receiver did not answer a ping', file=sys.stderr)
    sys.exit(1)
start = time.monotonic()
sent = 0
burst = os.environ.get('MIST_DTSC_PUSH_SMALL_FRAMES') == '1'
while i < len(units) and not paused():
    # With small frames, each write carries a whole GOP, as a sender with a backlog writes it, so
    # one read of the connection holds the keyframe and up to 2 s of frames behind it.
    end = i + 1
    while burst and end < len(units) and units[end][:4] == b'DTP2' and b'\x00\x08keyframe' not in units[end]:
        end += 1
    chunk = b''.join(units[i:end])
    s.sendall(chunk)
    sent += len(chunk)
    i = end
    ahead = sent / rate - (time.monotonic() - start)
    if ahead > 0:
        time.sleep(ahead)
    drain()
if i >= len(units):
    print('the source was sent before the feed paused', file=sys.stderr)
    sys.exit(1)
rest = units[i:]
tenth = len(rest) // 10
half = len(rest) // 2
for part in (rest[:tenth], rest[tenth:half], rest[half:], []):
    time.sleep(1.1)
    s.sendall(ping)
    for u in part:
        s.sendall(u)
drain()
print('closing with %d of %d units sent during the pause' % (len(rest), len(units)), file=sys.stderr)
s.close()
EOF

# The sink reads nothing until the buffer logs that it paused the feed for the recording (or 60 s
# passed, which fails the hold check below), then drains at sink_speed x the source bitrate.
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

push_rate=$(awk -v b="$source_bytes" -v d="$source_duration" -v s="$push_speed" 'BEGIN { printf "%d", b / d * s }')
"$python" "$pusher" "$capture" "$dtsc_port" "$push_rate" "$work/controller.log" 2>"$work/pusher.log" &
pusher_pid=$!
wait_for 20 "the stream to become active" "$work/controller.log" "Stream $stream became active"

recording_timeout=$((source_duration / sink_speed + 120))
("$timeout_program" "$recording_timeout" env TMP="$ipc_root" MIST_CONTROL=1 "$output_ebml" -s "$stream" -- - 2>"$work/output.log" | "$python" "$throttle" "$recording" "$sink_rate" "$work/controller.log" || true) &
recorder_pid=$!

pusher_status=0
wait "$pusher_pid" || pusher_status=$?
pusher_pid=
pauses_at_close=$(grep -c 'Processing feed paused' "$work/controller.log" || true)
resumes_at_close=$(grep -c 'Processing feed resumed' "$work/controller.log" || true)
wait "$recorder_pid" || true
recorder_pid=
cat "$work/pusher.log" >&2
if [ "$pusher_status" -ne 0 ]; then
  echo "the pusher failed with status $pusher_status" >&2
  exit 1
fi
if [ "$pauses_at_close" -le "$resumes_at_close" ]; then
  echo "the pusher closed outside a feed pause; it never left its tail unread" >&2
  exit 1
fi
if [ ! -s "$recording" ]; then
  echo "recording is empty" >&2
  exit 1
fi
source_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$source_media")
recorded_packets=$("$ffprobe" -v error -select_streams v:0 -count_packets \
  -show_entries stream=nb_read_packets -of default=nw=1:nk=1 "$recording")
echo "the pusher closed during a feed pause; recording holds $recorded_packets of $source_packets video packets" >&2
if grep -hE 'Data page .* was deleted|Timeout while waiting for requested key|data wait timeout|refused' \
  "$work"/*.log; then
  echo "processing readers lost source data" >&2
  exit 1
fi
# The push stops taking in packets where the buffer pauses the feed, so each pause finds the source
# about at the hold threshold, measured on the track the slowest reader is least ahead on. A push
# that handles everything one read of its connection brought runs on by all of it: most of a GOP of
# the small-frames source. With several tracks, a trailing track may still have to catch up until
# the buffer's next scan of its readers.
pause_leads=$(sed -n 's/.*Processing feed paused: source leads the slowest reader by \([0-9]*\)ms (hold at \([0-9]*\)ms).*/\1 \2/p' \
  "$work/controller.log")
echo "feed pauses (lead, hold in ms):" $pause_leads >&2
overshoot=$(echo "$pause_leads" | awk -v max="$max_overshoot" '$1 - $2 > max { print $1 "ms over a hold at " $2 "ms"; exit }')
if [ -n "$overshoot" ]; then
  echo "the feed paused with the source leading the recording by $overshoot; the push read past the hold" >&2
  exit 1
fi
if [ "$recorded_packets" -ne "$source_packets" ]; then
  echo "recording holds $recorded_packets video packets; source has $source_packets" >&2
  exit 1
fi
echo "the DTSC push that closed during a feed pause kept all $recorded_packets video packets"
