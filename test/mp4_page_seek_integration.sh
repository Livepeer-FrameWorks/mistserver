#!/bin/sh
set -eu

if [ "$#" -ne 6 ]; then
  echo "usage: $0 ffmpeg MistController MistInMP4 MistOutHTTPTS MistUtilNuke timeout" >&2
  exit 2
fi

if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the MP4 page seek checks" >&2
  exit 77
fi

ffmpeg=$1
controller=$2
input_mp4=$3
output_ts=$4
nuke=$5
timeout_program=$6

for program in "$ffmpeg" "$controller" "$input_mp4" "$output_ts" "$nuke" "$timeout_program"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the MP4 fixtures" >&2
  exit 77
fi
if [ ! -r /proc/self/stat ]; then
  echo "the input CPU time is read from /proc" >&2
  exit 77
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-mp4-page-seek.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
controller_pid=
# Every read that needs an input of its own gets a stream of its own, so no input is stopped and
# started again while the controller runs.
streams="mp4seekready mp4seekfirstearly mp4seekfirstlate mp4seekmixed mp4seekshort mp4seeklong"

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
    echo "MP4 page seek check failed; logs and artifacts preserved in $work" >&2
    tail -20 "$work/controller.log" >&2 2>/dev/null || true
  else
    rm -rf -- "$work"
  fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Many samples make the cost of finding a sample visible: 100 frames per second of a tiny picture
# with a little audio, repeated without re-encoding into 30 and 120 minutes. The muxer interleaves
# the two tracks in chunks of about a dozen samples each.
"$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=32x32:rate=100:duration=10" \
  -f lavfi -i "anullsrc=r=8000:cl=mono" -t 10 -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g 100 \
  -c:a aac -b:a 8k -shortest "$work/piece.mp4"
"$ffmpeg" -hide_banner -loglevel error -y -stream_loop 179 -i "$work/piece.mp4" -c copy "$work/short.mp4"
"$ffmpeg" -hide_banner -loglevel error -y -stream_loop 719 -i "$work/piece.mp4" -c copy "$work/long.mp4"
# The same ten minutes of video with and without the audio: alone, the video lands in two chunks
# of tens of thousands of samples.
"$ffmpeg" -hide_banner -loglevel error -y -stream_loop 59 -i "$work/piece.mp4" -c copy "$work/interleaved.mp4"
"$ffmpeg" -hide_banner -loglevel error -y -stream_loop 59 -i "$work/piece.mp4" -c copy -an "$work/videoonly.mp4"
# Fixtures written long before their headers keep those headers on every boot.
python3 -c 'import os, sys, time
for path in sys.argv[1:]:
    os.utime(path, (time.time() - 3600, time.time() - 3600))' "$work"/*.mp4

port=$(python3 "$(dirname "$0")/test_ports.py" 1 $$)
stream_config=
for stream in $streams; do
  case "$stream" in
    mp4seekready | mp4seekshort) source="$work/short.mp4" ;;
    *) source="$work/long.mp4" ;;
  esac
  stream_config="$stream_config${stream_config:+,}\"$stream\":{\"name\":\"$stream\",\"source\":\"$source\"}"
done
printf '%s\n' "{\"config\":{\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$port,\"username\":null},\"debug\":3,\"protocols\":[],\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15},\"streams\":{$stream_config}}" \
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

# Records part of a stream as TS: read <stream> <file> <start ms> <duration s>.
read_range() {
  attempt=0
  while :; do
    read_status=0
    rm -f -- "$work/$2"
    TMP="$ipc_root" MIST_CONTROL=1 "$timeout_program" 300 "$output_ts" -s "$1" "$work/$2?start=$3&duration=$4" \
      >"$work/$2.log" 2>&1 || read_status=$?
    if [ "$read_status" -eq 124 ]; then
      echo "reading $4 s from $3 ms of $1 did not finish within 300 s" >&2
      exit 1
    fi
    if [ -s "$work/$2" ]; then return 0; fi
    # An output that started before its session or the stream configuration was registered
    # gives up before the input is asked for anything; it is started again.
    attempt=$((attempt + 1))
    if [ "$attempt" -ge 5 ] || ! grep -qE 'could not connect to session|Could not get stream' "$work/$2.log"; then
      echo "reading $4 s from $3 ms of $1 recorded nothing" >&2
      exit 1
    fi
    sleep 1
  done
}
# The packets of a recording with their times and a checksum of each, without the container bytes
# that name the stream.
packets() {
  "$ffmpeg" -hide_banner -loglevel error -i "$work/$1" -map 0 -c copy -f framemd5 - | grep -v '^#'
}
same_packets() {
  packets "$1" >"$work/$1.packets"
  packets "$2" >"$work/$2.packets"
  [ -s "$work/$1.packets" ] && cmp -s "$work/$1.packets" "$work/$2.packets"
}
# CPU ticks the input processes of a stream have used so far.
input_ticks() {
  pids=$(pgrep -f "$input_mp4.* -s mp4seek$1 " || true)
  if [ -z "$pids" ]; then
    echo "the input of $1 is not running" >&2
    exit 1
  fi
  python3 -c 'import sys
total = 0
for pid in sys.argv[1:]:
    try:
        fields = open("/proc/%s/stat" % pid).read().rsplit(")", 1)[1].split()
    except OSError:
        continue
    total += int(fields[11]) + int(fields[12])
print(total)' $pids
}

# CPU seconds, in hundredths, that generating the header of a file takes the input.
header_cpu() {
  TMP="$ipc_root" MIST_CONTROL=1 python3 -c 'import resource, subprocess, sys
subprocess.run(sys.argv[1:], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
usage = resource.getrusage(resource.RUSAGE_CHILDREN)
print(int((usage.ru_utime + usage.ru_stime) * 100))' "$timeout_program" 300 "$input_mp4" -H -s mp4seekheader "$work/$1.mp4"
  if [ ! -s "$work/$1.mp4.dtsh" ]; then
    echo "the input wrote no header for $1" >&2
    exit 1
  fi
}

# The controller publishes the stream configuration a moment after it reports itself started.
attempt=0
until TMP="$ipc_root" MIST_CONTROL=1 "$timeout_program" 60 "$output_ts" -s mp4seekready \
  "$work/ready.ts?start=0&duration=1" >"$work/ready.ts.log" 2>&1 && [ -s "$work/ready.ts" ]; do
  attempt=$((attempt + 1))
  if [ "$attempt" -ge 10 ]; then
    echo "the test streams never became readable" >&2
    exit 1
  fi
  sleep 1
done

# A range is the same whether the input reaches it first or after it served later and earlier
# pages: going back starts the search over instead of reusing what the last page left.
read_range mp4seekfirstearly fresh-early.ts 600000 90
read_range mp4seekfirstlate fresh-late.ts 3000000 90
read_range mp4seekmixed late.ts 3000000 90
read_range mp4seekmixed early.ts 600000 90
read_range mp4seekmixed late-again.ts 3000000 90
same_packets fresh-early.ts early.ts ||
  { echo "a range read after a later one differs from that range read first" >&2; exit 1; }
same_packets fresh-late.ts late.ts ||
  { echo "a range read first differs from that range read by a fresh input" >&2; exit 1; }
same_packets fresh-late.ts late-again.ts ||
  { echo "a range read again after an earlier one differs from its first read" >&2; exit 1; }

# Reading a whole file loads it page by page. Finding each page's first sample must not walk the
# sample tables from the first sample, or reading four times the samples costs sixteen times the
# CPU instead of about four times.
for stream in short long; do
  read_range "mp4seek$stream" "head-$stream.ts" 0 1
  before=$(input_ticks "$stream")
  read_range "mp4seek$stream" "whole-$stream.ts" 0 7300
  after=$(input_ticks "$stream")
  eval "ticks_$stream=$((after - before))"
done
echo "input CPU ticks for a whole read: 30 minutes $ticks_short, 120 minutes $ticks_long"
size_short=$(wc -c <"$work/whole-short.ts")
size_long=$(wc -c <"$work/whole-long.ts")
if [ "$size_long" -lt $((size_short * 3)) ]; then
  echo "the whole read of 120 minutes recorded $size_long bytes against $size_short for 30 minutes" >&2
  exit 1
fi
if [ "$ticks_long" -gt $((ticks_short * 8 + 50)) ]; then
  echo "reading 120 minutes cost $ticks_long ticks of input CPU against $ticks_short for 30 minutes" >&2
  exit 1
fi

# Finding a sample's byte position sums the sizes of the samples before it in its chunk. The video
# alone in two big chunks indexes about as fast as with its samples spread over small chunks.
cpu_interleaved=$(header_cpu interleaved)
cpu_videoonly=$(header_cpu videoonly)
echo "input CPU hundredths for a header: small chunks $cpu_interleaved, two big chunks $cpu_videoonly"
if [ "$cpu_videoonly" -gt $((cpu_interleaved * 3 + 50)) ]; then
  echo "indexing the video in two big chunks took $cpu_videoonly hundredths of CPU against $cpu_interleaved" >&2
  exit 1
fi
