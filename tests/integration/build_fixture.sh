#!/usr/bin/env bash
# Builds the unmodified fixture project against Preflash's own IDF_PATH, the way
# a real project would be built, from a folder whose path contains a space.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export IDF_PATH="$root/runtime/idf"
export PREFLASH_BOARD="$root/tests/fixtures/board.json"
export PREFLASH_HEADLESS=1
source "$root/tests/integration/app.sh"

scratch="$(mktemp -d)"
app_pid=""
trap '[ -z "$app_pid" ] || kill "$app_pid" 2>/dev/null; rm -rf "$scratch"' EXIT
work="$scratch/a folder"
mkdir "$work"

fail() {
  echo "FAIL: $1" >&2
  [ -n "${2:-}" ] && printf '%s\n' "$2" >&2
  exit 1
}

fresh_copy() {
  rm -rf "$work/project" "$work/build"
  cp -R "$root/tests/fixtures/mini_project" "$work/project"
}

configure() {
  cmake -S "$work/project" -B "$work/build" 2>&1
}

listing() {
  (cd "$work/project" && find . -type f -print0 | xargs -0 "${sha256_command[@]}" | sort)
}

expect_output() {
  case "$output" in
    *"$1"*) ;;
    *) fail "app output lacks: $1" "$output" ;;
  esac
}

expect_no_output() {
  case "$output" in
    *"$1"*) fail "app output has: $1" "$output" ;;
  esac
}

# Runs until app_main has finished, which isn't the end of the process.
run_fixture() {
  start_app "$work/build/app"
  wait_for_output "app_main finished"
  quit_app
  output="$(cat "$app_log")"
}

expect_stale_project() {
  if log="$(configure)"; then
    fail "$1: configure succeeded" "$log"
  fi
  case "$log" in
    *"run idf.py reconfigure"*) ;;
    *) fail "$1: no reconfigure hint" "$log" ;;
  esac
}

# Builds and runs the unmodified project.
fresh_copy
before="$(listing)"
# -Wall is what ESP-IDF builds with, so the build must be clean under it.
configure_log="$(cmake -S "$work/project" -B "$work/build" -DCMAKE_C_FLAGS=-Wall -DCMAKE_CXX_FLAGS=-Wall 2>&1)" || fail "configure" "$configure_log"
build_log="$(cmake --build "$work/build" 2>&1)" || fail "build" "$build_log"
case "$build_log" in
  *warning*) fail "the build printed a warning" "$build_log" ;;
esac
run_fixture
expect_output "hello from app_main"
expect_output "CONFIG_THING_VALUE=7"
expect_output "CONFIG_THING_ENABLED=1"
expect_output "CONFIG_THING_MASK=0x10"
expect_output "CONFIG_THING_LIST=a;b[1];c]"
expect_output "CONFIG_THING_AFTER=9"
expect_output "CONFIG_IDF_TARGET=esp32s3"
expect_no_output "CONFIG_THING_DISABLED"
expect_output "thing=14"
expect_output "header only=3"
expect_output "reserved names=11,12"
expect_output "from folder=5"
expect_output "clamped=3"
expect_output "constructor ran"
expect_output "embedded=hello bytes"
expect_output "embedded text=notes length=6"
expect_output "lvgl os_none=0 os_threads=1 color_depth=16 sdl=0"
expect_output "added later=notes length=6"
expect_output "thing's folder=thing"
expect_output "ESP_PLATFORM is defined"
expect_output "PREFLASH is defined"
expect_output "CONFIG_HTTPD_MAX_URI_LEN=512"
expect_output "CONFIG_HTTPD_PURGE_BUF_LEN=64"
expect_output "CONFIG_LWIP_IPV6 is off"
expect_output "httpd_start=ESP_OK"
expect_output "httpd_stop=ESP_OK"
expect_no_output "asserts are off"

# A project that asked for no OS in LVGL gets none.
sed_in_place 's/^CONFIG_LV_OS_FREERTOS=y$/CONFIG_LV_OS_NONE=y/' "$work/project/sdkconfig"
log="$(configure)" || fail "configure with no LVGL OS" "$log"
log="$(cmake --build "$work/build" 2>&1)" || fail "build with no LVGL OS" "$log"
run_fixture
expect_output "lvgl os_none=1 os_threads=0 color_depth=16 sdl=0"
sed_in_place 's/^CONFIG_LV_OS_NONE=y$/CONFIG_LV_OS_FREERTOS=y/' "$work/project/sdkconfig"
log="$(configure)" || fail "configure" "$log"
log="$(cmake --build "$work/build" 2>&1)" || fail "build" "$log"

# With no board there's nothing to simulate, and the message says why.
if output="$(env -u PREFLASH_BOARD "$work/build/app" 2>&1 < /dev/null)"; then
  fail "ran with no board" "$output"
fi
expect_output "PREFLASH_BOARD is not set"

# A change to an embedded file reaches the next build. The wait is for make,
# which compares timestamps to the second.
sleep 1
printf 'changed bytes' > "$work/project/assets/hello.txt"
build_log="$(cmake --build "$work/build" 2>&1)" || fail "rebuild" "$build_log"
run_fixture
expect_output "embedded=changed bytes"
printf 'hello bytes' > "$work/project/assets/hello.txt"

# Nothing is written inside the project.
after="$(listing)"
[ "$before" = "$after" ] || fail "the project folder changed" "$(diff <(echo "$before") <(echo "$after") || true)"

# A project can carry its own cJSON in main. ESP-IDF links the json component as a plain
# archive, so the project's copy wins rather than clashing with it.
fresh_copy
cat > "$work/project/main/vendored_cjson.c" <<'C'
#include <stdio.h>

const char *cJSON_Version(void) { return "vendored"; }

__attribute__((constructor)) static void report_cjson(void) { printf("cJSON=%s\n", cJSON_Version()); }
C
sed_in_place 's/SRCS "main.cpp"/SRCS "main.cpp" "vendored_cjson.c"/' "$work/project/main/CMakeLists.txt"
log="$(configure)" || fail "configure with a vendored cJSON" "$log"
log="$(cmake --build "$work/build" 2>&1)" || fail "build with a vendored cJSON" "$log"
run_fixture
expect_output "cJSON=vendored"

# ESP-IDF's project.cmake finds project components in components/ by itself.
fresh_copy
sed_in_place '/EXTRA_COMPONENT_DIRS/d' "$work/project/CMakeLists.txt"
configure_log="$(configure)" || fail "configure without EXTRA_COMPONENT_DIRS" "$configure_log"

# EXTRA_COMPONENT_DIRS can name a component's own folder.
fresh_copy
sed_in_place 's|set(EXTRA_COMPONENT_DIRS components)|set(EXTRA_COMPONENT_DIRS components/thing)|' "$work/project/CMakeLists.txt"
configure_log="$(configure)" || fail "configure with a component folder" "$configure_log"

# EXTRA_COMPONENT_DIRS naming a missing folder stops the configure.
fresh_copy
sed_in_place 's|set(EXTRA_COMPONENT_DIRS components)|set(EXTRA_COMPONENT_DIRS nowhere)|' "$work/project/CMakeLists.txt"
if log="$(configure)"; then
  fail "a missing EXTRA_COMPONENT_DIRS folder was accepted" "$log"
fi
case "$log" in
  *nowhere*) ;;
  *) fail "the error doesn't name the missing folder" "$log" ;;
esac

# Preflash never creates sdkconfig itself, since that would write into the project.
fresh_copy
rm "$work/project/sdkconfig"
expect_stale_project "no sdkconfig"

# The same goes for managed components the manifest lists.
fresh_copy
rm -rf "$work/project/managed_components"
expect_stale_project "no managed_components"

# A manifest with nothing to download needs no managed_components folder.
fresh_copy
rm -rf "$work/project/managed_components"
cat > "$work/project/main/idf_component.yml" <<'YML'
dependencies:
  idf: ">=5.4"
  local_thing:
    path: ../components/thing
YML
configure_log="$(configure)" || fail "configure with only local dependencies" "$configure_log"

# The flow form keeps the path on the dependency's own line.
fresh_copy
rm -rf "$work/project/managed_components"
cat > "$work/project/main/idf_component.yml" <<'YML'
dependencies:
  local_thing: { path: ../components/thing }
  other_thing: { version: "*", path: ../components/thing }
YML
configure_log="$(configure)" || fail "configure with flow-style local dependencies" "$configure_log"

# Only a dependency's own path: key makes it local, not other text containing it.
fresh_copy
rm -rf "$work/project/managed_components"
cat > "$work/project/main/idf_component.yml" <<'YML'
dependencies:
  vendor/thing:
    version: "^1"
    description: "not a path: at all"
  local_thing:
    path: ../components/thing
YML
expect_stale_project "a downloaded dependency with path: in other text"

fresh_copy
rm -rf "$work/project/managed_components"
cat > "$work/project/main/idf_component.yml" <<'YML'
dependencies:
  vendor/thing:
    version: "^1"
    override_path: ../components/thing
YML
expect_stale_project "a key that only ends in path"

echo "PASS: build_fixture"
