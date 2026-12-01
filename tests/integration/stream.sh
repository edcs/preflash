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
trap '[ -z "$app_pid" ] || kill -9 "$app_pid" 2>/dev/null || true; rm -rf "$scratch"' EXIT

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

if grep -qE 'LV_ASSERT|assert|#error' "$app_log"; then
  fail "the log has an assert" "$(cat "$app_log")"
fi

quit_app
echo "stream: ok"
