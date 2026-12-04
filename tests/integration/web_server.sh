#!/usr/bin/env bash
# Runs a firmware web server headless and reaches it from the computer: pages, a WebSocket,
# the simulated Wi-Fi turning clients away, a reset, and two runs serving at once. The
# firmware asks for port 80; the script uses whichever port status says serves it.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
source "$root/tests/integration/app.sh"

scratch="$(mktemp -d)"
app_pid=""
second_pid=""
stop_all() {
  [ -z "$app_pid" ] || kill -9 "$app_pid" 2>/dev/null || true
  [ -z "$second_pid" ] || kill -9 "$second_pid" 2>/dev/null || true
  exec 4>&- 2>/dev/null || true
  rm -rf "$scratch"
}
trap stop_all EXIT

fail() {
  echo "FAIL: $1" >&2
  [ -n "${2:-}" ] && printf '%s\n' "$2" >&2
  exit 1
}

expect() {
  case "$2" in
    *"$1"*) ;;
    *) fail "expected $1" "$2" ;;
  esac
}

# Kept between runs, so that only what changed gets rebuilt. The second is a copy in a
# folder of its own, so it's a separate project with its own socket.
project="$root/build/integration/web_server/fixture"
second="$root/build/integration/web_server/second"
for dir in "$project" "$second"; do
  mkdir -p "$dir"
  rsync -a "$root/tests/fixtures/web_server_project/" "$dir/"
done

go build -C "$root" -o "$scratch/preflash" ./cmd/preflash
pf() { "$scratch/preflash" "$@"; }

# The computer's port that serves the project's port 80, from status.
host_port() {
  pf status --json --project "$1" | python3 -I -c '
import json, sys
ports = [p["host"] for p in json.load(sys.stdin)["web_ports"] if p["firmware"] == 80]
print(ports[0] if ports else "")'
}

get() { curl -sS --max-time 5 "$@"; }

# The first builds can take longer than a test's wait for output.
pf run --project "$project" --headless <<< "@sim quit" > /dev/null || fail "the fixture didn't build"
pf run --project "$second" --headless <<< "@sim quit" > /dev/null || fail "the copy didn't build"

start_app "$scratch/preflash" run --project "$project" --headless
wait_for_output "web: ready"
wait_for_output "wifi: got ip"
port="$(host_port "$project")"
[ -n "$port" ] || fail "status has no web port" "$(pf status --json --project "$project")"
base="http://localhost:$port"
if [ "$port" != 80 ]; then
  wait_for_output "preflash: the web server's port 80 is on localhost:$port"
fi
pf status --project "$project" | grep -qE "^web +localhost:$port( |$)" ||
  fail "preflash status doesn't show the port" "$(pf status --project "$project")"
expect "mdns: would answer as fixture.local" "$(cat "$app_log")"

# The pages.
[ "$(get "$base/hello?name=you")" = "hello you" ] || fail "GET with a query" "$(get -i "$base/hello?name=you")"
[ "$(get -X POST --data-binary 'some body' "$base/echo")" = "some body" ] || fail "POST echo"
[ "$(get "$base/chunks")" = "one,two,three" ] || fail "chunked reply" "$(get -i "$base/chunks")"
expect "Transfer-Encoding: chunked" "$(get -i "$base/chunks")"
redirect="$(get -i "$base/go")"
expect "302 Found" "$redirect"
expect "Location: /hello?name=go" "$redirect"
[ "$(get -L "$base/go")" = "hello go" ] || fail "following the redirect"
[ "$(get "$base/files/a/b.txt")" = "file /files/a/b.txt" ] || fail "wildcard URI"
missing="$(get -i "$base/nowhere")"
expect "404" "$missing"
expect "nothing here" "$missing"

# A WebSocket echo, with a client from Python's standard library.
cat > "$scratch/ws.py" <<'PY'
import base64, os, socket, sys

host, port = "localhost", int(sys.argv[1])
key = base64.b64encode(os.urandom(16)).decode()
s = socket.create_connection((host, port), timeout=5)
s.sendall((f"GET /ws HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\n"
           f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
           "Sec-WebSocket-Version: 13\r\n\r\n").encode())
reply = b""
def more():
    got = s.recv(1024)
    if not got:
        sys.exit("the server closed the connection")
    return got
while b"\r\n\r\n" not in reply:
    reply += more()
head, rest = reply.split(b"\r\n\r\n", 1)
assert head.startswith(b"HTTP/1.1 101"), head
text = b"over the socket"
mask = os.urandom(4)
s.sendall(bytes([0x81, 0x80 | len(text)]) + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(text)))
while len(rest) < 2 + len(text):
    rest += more()
assert rest[0] == 0x81 and rest[1] == len(text), rest
print(rest[2:2 + len(text)].decode())
PY
[ "$(python3 -I "$scratch/ws.py" "$port")" = "over the socket" ] || fail "WebSocket echo"

# Without Wi-Fi nobody reaches the board, and the server never hears of them.
pf hardware wifi off --project "$project" > /dev/null
wait_for_output "wifi: disconnected"
if get "$base/hello" > /dev/null 2>&1; then fail "a request got through with Wi-Fi off"; fi
pf hardware wifi mac --project "$project" > /dev/null
wait_for_output "wifi: got ip" 2
[ "$(get "$base/hello?name=back")" = "hello back" ] || fail "serving after Wi-Fi came back"
case "$(cat "$app_log")" in
  *"error in accept"*) fail "the server saw a turned-away connection" "$(cat "$app_log")" ;;
esac

# After a reset the board serves on the same port again.
pf hardware --project "$project" button RST tap > /dev/null
wait_for_output "web: ready" 2
wait_for_output "wifi: got ip" 3
[ "$(host_port "$project")" = "$port" ] || fail "the port changed across a reset"
[ "$(get "$base/hello?name=again")" = "hello again" ] || fail "serving after a reset"

# Firmware that stops its server and starts it again gets the same port.
get "$base/restart" > /dev/null || fail "asking for a restart"
wait_for_output "web: ready" 3
[ "$(host_port "$project")" = "$port" ] || fail "the port changed across httpd_stop and httpd_start"
[ "$(get "$base/hello?name=restarted")" = "hello restarted" ] || fail "serving after a restart"

# A second run on the same computer serves too, on a port of its own.
second_log="$scratch/second.log"
mkfifo "$scratch/second.in"
"$scratch/preflash" run --project "$second" --headless < "$scratch/second.in" > "$second_log" 2>&1 &
second_pid=$!
exec 4> "$scratch/second.in"
for tenths in $(seq 1 $(( ${PREFLASH_TEST_WAIT:-10} * 10 ))); do
  grep -qF "wifi: got ip" "$second_log" && break
  kill -0 "$second_pid" 2>/dev/null || fail "the second run stopped" "$(cat "$second_log")"
  sleep 0.1
done
grep -qF "wifi: got ip" "$second_log" || fail "the second run didn't join" "$(cat "$second_log")"
other="$(host_port "$second")"
[ -n "$other" ] && [ "$other" != "$port" ] || fail "the second run's port: $other"
if [ "$other" != 80 ]; then
  expect "port 80 is on localhost:$other" "$(cat "$second_log")"
fi
[ "$(get "http://localhost:$other/hello?name=two")" = "hello two" ] || fail "the second run doesn't serve"
[ "$(get "$base/hello?name=one")" = "hello one" ] || fail "the first run stopped serving"

printf '@sim quit\n' >&4
exec 4>&-
wait "$second_pid" || fail "the second run quit badly" "$(cat "$second_log")"
second_pid=""
quit_app
echo "PASS: web_server"
