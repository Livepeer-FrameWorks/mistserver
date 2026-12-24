#!/bin/sh
set -eu

# An input reads its source and cached header from a URL (a relay). The cached header was written for
# other bytes of that media: its part table is shifted by one frame. Pages then fail their part checks.
# The input cannot remove a header it read from a URL, so the next input ignores it, generates the header
# from the source and writes it back to the header URL, where it replaces the cached one.

if [ "$#" -ne 6 ]; then
  echo "usage: $0 ffmpeg MistController MistInEBML MistOutHTTPTS MistUtilNuke timeout" >&2
  exit 2
fi

if [ "${MIST_RUN_MEDIA_TESTS:-}" != "1" ]; then
  echo "set MIST_RUN_MEDIA_TESTS=1 to run the URL header mismatch check" >&2
  exit 77
fi

ffmpeg=$1
controller=$2
input_ebml=$3
output_ts=$4
nuke=$5
timeout_program=$6

for program in "$ffmpeg" "$controller" "$input_ebml" "$output_ts" "$nuke" "$timeout_program"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done
if ! "$ffmpeg" -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
  echo "ffmpeg lacks the libx264 encoder required for the fixtures" >&2
  exit 77
fi
if ! "$ffmpeg" -hide_banner -h bsf=noise 2>/dev/null | grep -q 'drop'; then
  echo "ffmpeg lacks the noise bitstream filter's drop option required for the fixtures" >&2
  exit 77
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-dtsh-url-mismatch.XXXXXX")
ipc_root="$work/ipc"
served="$work/served"
mkdir -p "$ipc_root" "$served"
controller_pid=
server_pid=

streams="dtshurl dtshurlheaderfull dtshurlheaderdropped"
nuke_streams() {
  for stream in $streams; do
    TMP="$ipc_root" MIST_CONTROL=1 "$nuke" "$stream" >/dev/null 2>&1 || true
  done
}
# Stream locks outlive a killed input; a previous run must not hold them.
nuke_streams

cleanup() {
  status=$?
  nuke_streams
  if [ -n "$server_pid" ]; then kill "$server_pid" >/dev/null 2>&1 || true; fi
  if [ -n "$controller_pid" ]; then
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  if [ "$status" -ne 0 ]; then
    echo "URL header mismatch check failed; logs and artifacts preserved in $work" >&2
    grep -E 'header|Header|blacklist|Aborting page load' "$work/controller.log" 2>/dev/null | tail -20 >&2 || true
  else
    rm -rf -- "$work"
  fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Two muxes of the same frames; the second lacks one inter frame of the first key interval.
"$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=160x90:rate=25:duration=4" \
  -c:v libx264 -pix_fmt yuv420p -preset ultrafast -g 25 -bf 0 -an "$work/full.mkv"
"$ffmpeg" -hide_banner -loglevel error -y -i "$work/full.mkv" -c copy -bsf:v 'noise=drop=eq(n\,10)' "$work/dropped.mkv"

controller_port=$(python3 "$(dirname "$0")/test_ports.py" 2 $$)
http_port=$((controller_port + 1))

python3 - "$served" "$http_port" "$work/puts.log" >"$work/server.log" 2>&1 <<'PY' &
import http.server, os, sys

root, port, put_log = sys.argv[1], int(sys.argv[2]), sys.argv[3]

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def path_on_disk(self):
        return os.path.join(root, os.path.basename(self.path.split("?", 1)[0]))

    def send_file(self, head):
        path = self.path_on_disk()
        if not os.path.isfile(path):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        data = open(path, "rb").read()
        start, end = 0, len(data) - 1
        ranged = self.headers.get("Range", "")
        if ranged.startswith("bytes="):
            first, _, last = ranged[6:].partition("-")
            start = int(first) if first else 0
            end = min(int(last), len(data) - 1) if last else len(data) - 1
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, len(data)))
        else:
            self.send_response(200)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        self.end_headers()
        if not head:
            self.wfile.write(data[start:end + 1])

    def do_HEAD(self):
        self.send_file(True)

    def do_GET(self):
        self.send_file(False)

    def do_PUT(self):
        body = b""
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            while True:
                size = int(self.rfile.readline().split(b";")[0].strip(), 16)
                if size == 0:
                    self.rfile.readline()
                    break
                body += self.rfile.read(size)
                self.rfile.readline()
        else:
            body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        path = self.path_on_disk()
        with open(path + ".put", "wb") as f:
            f.write(body)
        os.replace(path + ".put", path)
        with open(put_log, "a") as f:
            f.write("%s %d\n" % (os.path.basename(path), len(body)))
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass

http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
PY
server_pid=$!

printf '%s\n' "{\"config\":{\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$controller_port,\"username\":null},\"debug\":4,\"protocols\":[],\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":1,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15},\"streams\":{\"dtshurl\":{\"name\":\"dtshurl\",\"source\":\"http://127.0.0.1:$http_port/media.mkv\"}}}" \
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

# Headers generated from each mux, as an input writes them for a local file.
header_of() {
  cp "$work/$1.mkv" "$work/headers-$1.mkv"
  TMP="$ipc_root" MIST_CONTROL=1 "$timeout_program" 60 "$input_ebml" -H -s "dtshurlheader$1" "$work/headers-$1.mkv" \
    >"$work/header-$1.log" 2>&1
  if [ ! -s "$work/headers-$1.mkv.dtsh" ]; then
    echo "the input wrote no header for $1" >&2
    exit 1
  fi
}
header_of full
header_of dropped
if cmp -s "$work/headers-full.mkv.dtsh" "$work/headers-dropped.mkv.dtsh"; then
  echo "the two muxes have the same header; the fixture does not shift the part table" >&2
  exit 1
fi

# The URL serves the second mux with the header of the first.
cp "$work/dropped.mkv" "$served/media.mkv"
cp "$work/headers-full.mkv.dtsh" "$served/media.mkv.dtsh"

# Viewers read the stream until the cached header was replaced, or give up.
replaced=
for viewer in 1 2 3 4 5 6; do
  TMP="$ipc_root" MIST_CONTROL=1 "$timeout_program" 20 "$output_ts" -s dtshurl "$work/view$viewer.ts?start=0&duration=4" \
    >"$work/view$viewer.log" 2>&1 || true
  if [ -n "$replaced" ]; then break; fi
  if grep -q '^media.mkv.dtsh ' "$work/puts.log" 2>/dev/null; then replaced=$viewer; fi
  sleep 1
done

frames() {
  "$ffmpeg" -hide_banner -loglevel error -i "$1" -map 0:v -c copy -f framemd5 - 2>/dev/null | grep -vc '^#' || true
}
if ! grep -q 'NOT FULLY buffered' "$work"/view*.log; then
  echo "pages loaded although the cached header does not describe the source; the fixture is ineffective" >&2
  exit 1
fi
if [ -z "$replaced" ]; then
  echo "the cached header read from a URL was never regenerated: no header was written back" >&2
  exit 1
fi
if cmp -s "$served/media.mkv.dtsh" "$work/headers-full.mkv.dtsh"; then
  echo "the header written back is the cached header that does not describe the source" >&2
  exit 1
fi
want=$(frames "$work/dropped.mkv")
got=$(frames "$work/view$viewer.ts")
if [ "$got" != "$want" ]; then
  echo "a viewer after the header was regenerated read $got of $want frames" >&2
  exit 1
fi
