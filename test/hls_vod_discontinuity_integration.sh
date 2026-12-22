#!/bin/sh
# A VOD HLS playlist whose segments restart their timestamps at every EXT-X-DISCONTINUITY, without
# EXT-X-PROGRAM-DATE-TIME to place them by. The header places each segment after the one before
# it. Every page a reader loads has to carry the times the header gave its packets, whichever
# segment the page starts in: a reader that starts in the last segment, and one that reads the
# whole stream page by page, both get every frame of what they asked for.
#
# A playlist without program date times whose timestamps simply continue needs no offset for any
# segment, so its header lists none. It plays from the input that wrote the header and from one
# that reads it back.
set -eu

if [ "$#" -ne 7 ]; then
  echo "usage: $0 ffmpeg ffprobe MistController MistInHLS MistOutHTTPTS MistUtilNuke timeout" >&2
  exit 2
fi

if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the HLS discontinuity checks" >&2
  exit 77
fi

ffmpeg=$1
ffprobe=$2
controller=$3
input_hls=$4
output_ts=$5
nuke=$6
timeout_program=$7

for program in "$ffmpeg" "$ffprobe" "$controller" "$input_hls" "$output_ts" "$nuke" "$timeout_program"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the HLS fixtures" >&2
  exit 77
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-hls-discontinuity.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
controller_pid=
# Each reader gets a stream, and so an input, of its own.
streams="hlsdiscready hlsdisclate hlsdiscwhole hlscontfirst hlscontread"

cleanup() {
  status=$?
  for stream in $streams; do
    TMP="$ipc_root" MIST_CONTROL=1 "$nuke" "$stream" >/dev/null 2>&1 || true
  done
  if [ -n "$controller_pid" ]; then
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  if [ "$status" -ne 0 ]; then
    echo "HLS discontinuity check failed; logs and artifacts preserved in $work" >&2
  else
    rm -rf -- "$work"
  fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Three segments of 60 s, each encoded on its own so that each starts at the same timestamp, with
# a keyframe every second. Pages hold about a minute each, so pages start inside the later segments
# and loading one starts reading there.
segments=3
seconds=60
fps=25
playlist="$work/chapter.m3u8"
printf '#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%s\n#EXT-X-PLAYLIST-TYPE:VOD\n' "$seconds" >"$playlist"
i=0
while [ "$i" -lt "$segments" ]; do
  "$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=64x36:rate=$fps:duration=$seconds" \
    -f lavfi -i "sine=frequency=$((440 + i * 110)):sample_rate=48000:duration=$seconds" \
    -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g "$fps" -c:a aac -b:a 32k -f mpegts "$work/seg$i.ts"
  if [ "$i" -gt 0 ]; then printf '#EXT-X-DISCONTINUITY\n' >>"$playlist"; fi
  printf '#EXTINF:%s.000,\nseg%s.ts\n' "$seconds" "$i" >>"$playlist"
  i=$((i + 1))
done
printf '#EXT-X-ENDLIST\n' >>"$playlist"
continuous="$work/continuous.m3u8"
"$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=64x36:rate=$fps:duration=20" \
  -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g "$fps" -an -f hls -hls_time 10 -hls_playlist_type vod \
  -hls_segment_filename "$work/cont%d.ts" "$continuous"
python3 -c 'import os, sys, time
for path in sys.argv[1:]:
    os.utime(path, (time.time() - 3600, time.time() - 3600))' "$work"/*.ts "$playlist"

port=$(python3 "$(dirname "$0")/test_ports.py" 1 $$)
stream_config=
for stream in $streams; do
  case "$stream" in
    hlscont*) source="$continuous" ;;
    *) source="$playlist" ;;
  esac
  stream_config="$stream_config${stream_config:+,}\"$stream\":{\"name\":\"$stream\",\"source\":\"$source\"}"
done
printf '%s\n' "{\"config\":{\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$port,\"username\":null},\"debug\":4,\"protocols\":[],\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15},\"streams\":{$stream_config}}" \
  >"$work/config.json"
TMP="$ipc_root" MIST_CONTROL=1 "$controller" -c "$work/config.json" -C r -L "$work/controller.log" >/dev/null 2>&1 &
controller_pid=$!
attempt=0
until grep -q 'Controller started' "$work/controller.log" 2>/dev/null; do
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 100 ] || ! kill -0 "$controller_pid" 2>/dev/null; then
    echo "test controller did not become ready" >&2
    exit 1
  fi
  sleep 0.05
done

# Records part of a stream as TS: read_range <stream> <file> <start ms> <duration s>.
read_range() {
  attempt=0
  while :; do
    read_status=0
    rm -f -- "$work/$2"
    TMP="$ipc_root" MIST_CONTROL=1 "$timeout_program" 120 "$output_ts" -s "$1" "$work/$2?start=$3&duration=$4" \
      >"$work/$2.log" 2>&1 || read_status=$?
    if [ "$read_status" -eq 124 ]; then
      echo "reading $4 s from $3 ms of $1 did not finish within 120 s" >&2
      exit 1
    fi
    if [ -s "$work/$2" ]; then return 0; fi
    # An output that started before its session or the stream configuration was registered
    # gives up before the input is asked for anything; it is started again.
    attempt=$((attempt + 1))
    if [ "$attempt" -ge 5 ] || ! grep -qE 'could not connect to session|Could not get stream' "$work/$2.log"; then
      echo "reading $4 s from $3 ms of $1 recorded nothing" >&2
      grep -E 'FAIL|wrong order|NOT FULLY' "$work/$2.log" | head -5 >&2 || true
      exit 1
    fi
    sleep 1
  done
}
# Video frames in a recording, and the span of their presentation times in ms.
video_frames() {
  "$ffprobe" -v error -select_streams v:0 -show_entries packet=pts -of csv=p=0 "$work/$1" 2>/dev/null |
    python3 -c 'import sys
fields = (line.strip().split(",")[0] for line in sys.stdin)
times = sorted(int(field) for field in fields if field.isdigit())
print(len(times), round((times[-1] - times[0]) / 90) if times else 0)'
}

# The first read writes the header.
read_range hlsdiscready ready.ts 0 1

# The continuous playlist plays from the input that indexed it and from one that reads its header.
for stream in hlscontfirst hlscontread; do
  read_range "$stream" "$stream.ts" 12000 5
  set -- $(video_frames "$stream.ts")
  if [ "$1" -lt $((5 * fps - fps)) ]; then
    echo "a read of 5 s of the continuous playlist through $stream got $1 video frames" >&2
    exit 1
  fi
done

# A reader that starts in the last segment loads its first page there.
start=$(((2 * seconds + 5) * 1000))
read_range hlsdisclate late.ts "$start" 10
set -- $(video_frames late.ts)
echo "a read of 10 s from ${start} ms got $1 frames spanning $2 ms"
if [ "$1" -lt $((10 * fps - fps)) ]; then
  echo "a read of 10 s from the last segment got $1 video frames" >&2
  exit 1
fi

# A reader of the whole stream loads it page by page across both discontinuities.
read_range hlsdiscwhole whole.ts 0 $((segments * seconds + 10))
set -- $(video_frames whole.ts)
echo "a read of the whole stream got $1 frames spanning $2 ms"
if [ "$1" -ne $((segments * seconds * fps)) ] || [ "$2" -lt $(((segments * seconds - 1) * 1000)) ]; then
  echo "a read of the whole stream got $1 of $((segments * seconds * fps)) video frames over $2 ms" >&2
  exit 1
fi
