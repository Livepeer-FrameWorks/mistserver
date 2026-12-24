#!/usr/bin/env bash
# ebml_mismatched_header_integration.sh <ffmpeg> <ebml_malformed_block_test>
# Reads Matroska files by an index generated for other bytes: a shorter or longer mux of the same
# frames, the same file with bytes inserted before its media, and a truncated copy. Every seek then
# lands inside frame data, which the input parses as elements; that may lose packets but must never
# crash the input.
set -euo pipefail
ffmpeg=$1
probe=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$ffmpeg" -hide_banner -loglevel error -y \
  -f lavfi -i "testsrc2=size=640x360:rate=25:duration=10" \
  -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=10" \
  -c:v libx264 -preset ultrafast -g 25 -bf 2 -pix_fmt yuv420p -c:a aac -b:a 64k \
  -cluster_time_limit 1000 "$work/full.mkv"
"$ffmpeg" -hide_banner -loglevel error -y -i "$work/full.mkv" -map 0 -c copy -bsf:v 'noise=drop=eq(n\,10)' \
  "$work/dropped.mkv"
python3 - "$work" <<'PY'
import os, sys
work = sys.argv[1]
data = open(os.path.join(work, "full.mkv"), "rb").read()
# Insert bytes after the first cluster header so every later byte position moves.
first_cluster = data.find(b"\x1f\x43\xb6\x75")
for count in range(1, 41):
    junk = bytes((i * 151 + count * 31) & 0xFF for i in range(count))
    with open(os.path.join(work, "shifted-%d.mkv" % count), "wb") as f:
        f.write(data[:first_cluster + 12] + junk + data[first_cluster + 12:])
with open(os.path.join(work, "truncated.mkv"), "wb") as f:
    f.write(data[:len(data) // 2])
PY
status=0
run() {
  if ! "$probe" "$work/$1" "$work/$2" >"$work/probe.log" 2>&1; then
    tail -5 "$work/probe.log" >&2
    echo "FAIL: reading $2 by the header of $1 crashed or failed" >&2
    status=1
  fi
}
run full.mkv dropped.mkv
run dropped.mkv full.mkv
for count in $(seq 1 40); do
  run "shifted-$count.mkv" full.mkv
  run full.mkv "shifted-$count.mkv"
done
# Keys past the end of the source: their seeks must fail rather than wait for bytes that never come.
run full.mkv truncated.mkv
exit $status
