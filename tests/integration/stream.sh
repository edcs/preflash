#!/usr/bin/env bash
# Builds a C project on LVGL 9.2 with the FreeRTOS OS layer and the json component, boots it
# headless, and drives it through the control socket. LVGL comes from the test suite's
# download, so build that first.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
source "$root/tests/integration/app.sh"

lvgl="$root/build/tests/_deps/lvgl92-src"
[ -f "$lvgl/lvgl.h" ] || { echo "FAIL: no LVGL 9.2 in $lvgl: build tests/runtime first" >&2; exit 1; }

scratch="$(mktemp -d)"
app_pid=""
server_pid=""
trap '[ -z "$app_pid" ] || kill -9 "$app_pid" 2>/dev/null || true; [ -z "$server_pid" ] || kill "$server_pid" 2>/dev/null || true; rm -rf "$scratch"' EXIT

fail() {
  echo "FAIL: $1" >&2
  [ -n "${2:-}" ] && printf '%s\n' "$2" >&2
  exit 1
}

# Kept between runs, so that only what changed gets rebuilt.
project="$root/build/integration/stream/stream_fixture"
mkdir -p "$project/managed_components"
rsync -a "$root/tests/fixtures/stream_project/" "$project/"
rsync -a --exclude /demos --exclude /docs --exclude /examples --exclude /tests \
  "$lvgl/" "$project/managed_components/lvgl__lvgl/"

go build -C "$root" -o "$scratch/preflash" ./cmd/preflash
pf() { "$scratch/preflash" "$@"; }

# The first build can take longer than a test's wait for output.
pf run --project "$project" --headless <<< "@sim quit" || fail "the project didn't build and run"

start_app "$scratch/preflash" run --project "$project" --headless
wait_for_output "ready"

wait_for_output "psram: 8388608"
# The hardware panel's settings are kept per project, so an earlier run that stopped half way
# can have left Wi-Fi off or the internet offline. The firmware retries its join every second.
pf hardware --project "$project" wifi mac > /dev/null
pf hardware --project "$project" internet real > /dev/null
wait_for_output "wifi: got ip"

pf send --project "$project" json
wait_for_output "json: name=stream count=3"

pf send --project "$project" probe
wait_for_output "probe: 0x18 ok"
wait_for_output "probe: 0x7e not found"
wait_for_output "probe: scratch device removed"

# Writes block at the I2S rate: a second of sound takes about a second to write.
pf send --project "$project" "tone 1000"
wait_for_output "tone: wrote"
tone_line="$(grep -o 'tone: wrote [0-9]* frames in [0-9]* ms' "$app_log" | tail -1)"
read -r tone_frames tone_ms <<< "$(sed -E 's/tone: wrote ([0-9]+) frames in ([0-9]+) ms/\1 \2/' <<< "$tone_line")"
[ "$tone_frames" -ge 44100 ] && [ "$tone_frames" -le 44541 ] || fail "the tone wrote $tone_frames frames" "$tone_line"
[ "$tone_ms" -ge 900 ] || fail "the tone took $tone_ms ms, so writes didn't pace" "$tone_line"

# LVGL drew the QR code and the label, so the frame holds more than one colour.
pf shot --project "$project" "$scratch/frame.bmp"
python3 -I - "$scratch/frame.bmp" <<'PY' || fail "the screen is blank"
import sys
data = open(sys.argv[1], "rb").read()
assert len(data) > 480 * 480, "too small"
assert len(set(data[1024:])) > 1, "one colour"
PY

# A tone server on a free loopback port: 440 Hz, 16-bit stereo at 44.1 kHz, for as long as
# a client reads. The OS picks the port and the server prints it.
cat > "$scratch/tone_server.py" <<'PY'
import math, socket, struct, threading

listener = socket.socket()
listener.bind(("127.0.0.1", 0))
listener.listen(4)
print(listener.getsockname()[1], flush=True)

samples = b"".join(
    struct.pack("<hh", v, v)
    for v in (int(8000 * math.sin(2 * math.pi * 440 * i / 44100)) for i in range(44100))
)

def serve(conn):
    try:
        while True:
            conn.sendall(samples)
    except OSError:
        pass
    finally:
        conn.close()

while True:
    conn, _ = listener.accept()
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
PY
python3 -I "$scratch/tone_server.py" > "$scratch/port" &
server_pid=$!
for _ in $(seq 1 50); do [ -s "$scratch/port" ] && break; sleep 0.1; done
port="$(cat "$scratch/port")"
[ -n "$port" ] || fail "the tone server didn't start"

hw() { pf hardware --project "$project" "$@" > /dev/null; }
# The newest "stream: <n> bytes" count, or 0.
last_bytes() { grep -oE 'stream: [0-9]+ bytes' "$app_log" | tail -1 | grep -oE '[0-9]+' || echo 0; }
# Waits for a log line after the first $2 matches of it, so an older line doesn't count.
wait_for_new() { wait_for_output "$1" "$(( $(grep -cF -- "$1" "$app_log" || true) + 1 ))"; }

# 1. A stream connects and carries sound.
pf send --project "$project" "stream 127.0.0.1 $port"
wait_for_output "stream: connected"
for _ in $(seq 1 50); do
  [ "$(last_bytes)" -gt 0 ] && break
  sleep 0.1
done
[ "$(last_bytes)" -gt 0 ] || fail "no bytes line after connecting" "$(cat "$app_log")"

# 2. Out of range, the link drops and the socket is cut.
connected_before="$(grep -cF "stream: connected" "$app_log" || true)"
hw wifi off
PREFLASH_TEST_WAIT=2 wait_for_output "stream: recv failed ECONNABORTED"
PREFLASH_TEST_WAIT=2 wait_for_output "stream: connect failed EHOSTUNREACH"
wait_for_output "wifi: disconnected 201"

# 3. Back on the computer's connection, the stream comes back.
hw wifi mac
PREFLASH_TEST_WAIT=10 wait_for_output "wifi: got ip" 2
wait_for_output "stream: connected" "$((connected_before + 1))"

# 4. Offline, the stream on loopback keeps going, a public address is cut off, and the
# computer's own name still answers.
hw internet offline
before="$(last_bytes)"
for _ in $(seq 1 50); do
  [ "$(last_bytes)" -gt "$before" ] && break
  sleep 0.1
done
[ "$(last_bytes)" -gt "$before" ] || fail "the stream stopped when the internet went offline" "$(cat "$app_log")"
pf send --project "$project" "reach 203.0.113.1 9"
wait_for_output "reach: failed ENETUNREACH"
pf send --project "$project" "reach localhost $port"
wait_for_output "reach: ok"

# 5. Stop.
hw internet real
pf send --project "$project" "stream stop"

if grep -qE 'LV_ASSERT|assert|#error' "$app_log"; then
  fail "the log has an assert" "$(cat "$app_log")"
fi

quit_app
echo "stream: ok"
