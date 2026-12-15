#!/bin/sh
# A stream info request (json_ and info_) runs PLAY_REWRITE before it answers. The
# trigger receives the request's Origin and Referer headers, its session token (a
# bearer token or a jwt query value) and its User-Agent, so the handler can apply a
# playback policy to stream info as it does to media.
set -eu

if [ "$#" -ne 4 ]; then
  echo "usage: $0 curl MistController MistOutHTTP MistUtilNuke" >&2
  exit 2
fi

curl=$1
controller=$2
output_http=$3
util_nuke=$4
for program in "$curl" "$controller" "$output_http" "$util_nuke"; do
  if [ ! -x "$program" ]; then
    echo "required executable is unavailable: $program" >&2
    exit 77
  fi
done

work=$(mktemp -d "${TMPDIR:-/tmp}/mist-status-rewrite.XXXXXX")
ipc_root="$work/ipc"
mkdir -p "$ipc_root"
stream="statusrewrite$$"
controller_pid=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$status" -ne 0 ]; then
    echo "stream info PLAY_REWRITE integration failed; logs follow:" >&2
    for log in "$work"/*.log "$work"/*.txt; do
      if [ -f "$log" ]; then
        echo "Log: $log" >&2
        tail -60 "$log" >&2
      fi
    done
  fi
  if [ -n "$controller_pid" ]; then
    TMP="$ipc_root" MIST_CONTROL=1 "$util_nuke" "$stream" >/dev/null 2>&1 || true
    kill -INT "$controller_pid" >/dev/null 2>&1 || true
    wait "$controller_pid" >/dev/null 2>&1 || true
  fi
  rm -rf -- "$work"
  exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Each call stores its payload in its own numbered file and keeps the requested stream.
rewrite="$work/play_rewrite.sh"
cat >"$rewrite" <<EOF
#!/bin/sh
n=\$(ls "$work"/call.* 2>/dev/null | wc -l | tr -d ' ')
cat >"$work/call.\$n.tmp"
mv "$work/call.\$n.tmp" "$work/call.\$n"
printf '%s' "$stream"
EOF
chmod +x "$rewrite"

api_port=$(python3 "$(dirname "$0")/test_ports.py" 2 $$)
http_port=$((api_port + 1))
config="$work/config.json"
printf '%s\n' \
  "{\"auto_push\":null,\"bandwidth\":{\"exceptions\":[\"::1\",\"127.0.0.0/8\"]},\"config\":{\"accesslog\":\"LOG\",\"controller\":{\"interface\":\"127.0.0.1\",\"port\":$api_port,\"username\":null},\"debug\":4,\"defaultStream\":null,\"prometheus\":\"\",\"protocols\":[{\"connector\":\"HTTP\",\"interface\":\"127.0.0.1\",\"port\":$http_port}],\"serverid\":null,\"sessionInputMode\":15,\"sessionOutputMode\":15,\"sessionStreamInfoMode\":3,\"sessionUnspecifiedMode\":0,\"sessionViewerMode\":14,\"tknMode\":15,\"triggers\":{\"PLAY_REWRITE\":[{\"handler\":\"$rewrite\",\"sync\":true,\"default\":\"\"}]},\"trustedproxy\":[]},\"extwriters\":null,\"jwks\":null,\"push_settings\":{\"maxspeed\":0,\"wait\":3},\"streamkeys\":null,\"streams\":{\"$stream\":{\"name\":\"$stream\",\"source\":\"push://\"}},\"variables\":null}" \
  >"$config"

# A trigger handler is a configured command, so only one MIST_ALLOWED_COMMANDS names runs.
TMP="$ipc_root" MIST_CONTROL=1 MIST_ALLOWED_COMMANDS="$rewrite" "$controller" -c "$config" -C r -L "$work/controller.log" &
controller_pid=$!

# wait_for <seconds> <description> <command...>: polls until the command succeeds.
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
    sleep 0.2
  done
}
connectors_started() {
  started=$(grep -c 'Started connector' "$work/controller.log" 2>/dev/null || true)
  [ "${started:-0}" -ge 1 ]
}
wait_for 30 "the test controller and its HTTP connector" connectors_started
http_ready() { "$curl" -s -o /dev/null "http://127.0.0.1:$http_port/"; }
wait_for 10 "the HTTP connector to accept connections" http_ready

# check_call <n> <description> <expected payload>: compares one trigger call with the expected lines.
check_call() {
  call="$work/call.$1"
  wait_for 10 "PLAY_REWRITE call $1 ($2)" test -f "$call"
  if [ "$(cat "$call")" != "$3" ]; then
    echo "PLAY_REWRITE for $2 sent:" >&2
    cat "$call" >&2
    echo "expected:" >&2
    printf '%s\n' "$3" >&2
    exit 1
  fi
}

"$curl" -s -o "$work/json-body.txt" \
  -H "Origin: https://embed.example" -H "Referer: https://embed.example/watch?v=1" \
  -H "Authorization: Bearer header.token.sig" -A "Mozilla/5.0 (X11; Linux x86_64) Firefox/133.0" \
  "http://127.0.0.1:$http_port/json_$stream.js?metaeverywhere=1"
check_call 0 "a json_ request with Origin, Referer and a bearer token" "$stream
127.0.0.1
HTTP
http://127.0.0.1:$http_port/json_$stream.js?metaeverywhere=1
https://embed.example
https://embed.example/watch?v=1
header.token.sig
Mozilla/5.0 (X11; Linux x86_64) Firefox/133.0"

"$curl" -s -o "$work/info-body.txt" -H "User-Agent:" "http://127.0.0.1:$http_port/info_$stream.js?jwt=query.token.sig"
check_call 1 "an info_ request without headers and with a jwt query token" "$stream
127.0.0.1
HTTP
http://127.0.0.1:$http_port/info_$stream.js?jwt=query.token.sig


query.token.sig"

echo "PASS: stream info PLAY_REWRITE carries the viewer's Origin, Referer, session token and User-Agent"
