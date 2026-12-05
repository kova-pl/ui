#!/bin/sh
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
KOVAR_BIN=${KOVAR_BIN:-${KEEL_BIN:-}}
if [ -z "$KOVAR_BIN" ] && [ -x "$repo_dir/../keel/build/keelc" ]; then
    KOVAR_BIN="$repo_dir/../keel/build/keelc"
fi
if [ -z "$KOVAR_BIN" ] && [ -x "$repo_dir/../kovar/build/kovar" ]; then
    KOVAR_BIN="$repo_dir/../kovar/build/kovar"
fi
if [ -z "$KOVAR_BIN" ]; then
    KOVAR_BIN=$(command -v kovar || command -v keelc || true)
fi
if ! compiler=$(command -v "$KOVAR_BIN"); then
    printf 'Cannot find kovar at %s. Set KOVAR_BIN to the compiler executable.\n' "$KOVAR_BIN" >&2
    exit 1
fi
compiler=$(CDPATH= cd -- "$(dirname -- "$compiler")" && pwd -P)/$(basename -- "$compiler")

build_dir=$(mktemp -d "${TMPDIR:-/tmp}/kovar-ui-test.XXXXXXXX")
trap 'cmake -E rm -r "$build_dir"' EXIT

cmake -S "$repo_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug "-DKOVAR_UI_KOVAR_BIN=$compiler"
cmake --build "$build_dir" --config Debug --parallel

test_status=0
ctest --test-dir "$build_dir" -C Debug --output-on-failure || test_status=$?

kovar_ui="$build_dir/kovar-ui"
if [ ! -x "$kovar_ui" ]; then
    kovar_ui="$build_dir/Debug/kovar-ui"
fi
sim_test="$build_dir/tests/kovar_ui_sim_pipeline_tests"
if [ ! -x "$sim_test" ]; then
    sim_test="$build_dir/Debug/tests/kovar_ui_sim_pipeline_tests"
fi
if [ ! -x "$sim_test" ]; then
    printf 'Cannot find the simulator evidence test executable.\n' >&2
    exit 1
fi
verify_status=0
"$kovar_ui" verify --fixtures "$repo_dir/conformance/fixtures" \
    --evidence "$build_dir/.kovar-cache/ui-evidence.jsonl" \
    --host-binary "sim=$sim_test" \
    --require-hosts sim --format=json || verify_status=$?
help=$("$kovar_ui" --help)
printf '%s\n' "$help" | grep -F 'usage: kovar-ui <command>'
printf '%s\n' "$help" | grep -F 'verify  Verify RFC-0010/0011'
if [ "$test_status" -ne 0 ]; then
    exit "$test_status"
fi
exit "$verify_status"
