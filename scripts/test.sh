#!/bin/sh
# SPDX-License-Identifier: Apache-2.0 OR MIT
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
compiler=""
if [ -n "${KOVA_BIN:-}" ]; then
    if ! compiler=$(command -v "$KOVA_BIN"); then
        printf 'Cannot find kova at %s. Set KOVA_BIN to the compiler executable.\n' "$KOVA_BIN" >&2
        exit 1
    fi
elif [ -x "$repo_dir/../kova/build/kova" ]; then
    compiler="$repo_dir/../kova/build/kova"
else
    compiler=$(command -v kova || true)
fi
if [ -n "$compiler" ]; then
    compiler=$(CDPATH= cd -- "$(dirname -- "$compiler")" && pwd -P)/$(basename -- "$compiler")
fi

build_dir=$(mktemp -d "${TMPDIR:-/tmp}/kova-ui-test.XXXXXXXX")
trap 'cmake -E rm -r "$build_dir"' EXIT

cmake -S "$repo_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug "-DKOVA_UI_KOVA_BIN=$compiler"
cmake --build "$build_dir" --config Debug --parallel

test_status=0
ctest --test-dir "$build_dir" -C Debug --output-on-failure || test_status=$?

kova_ui="$build_dir/kova-ui"
if [ ! -x "$kova_ui" ]; then
    kova_ui="$build_dir/Debug/kova-ui"
fi
sim_test="$build_dir/tests/kova_ui_sim_pipeline_tests"
if [ ! -x "$sim_test" ]; then
    sim_test="$build_dir/Debug/tests/kova_ui_sim_pipeline_tests"
fi
if [ ! -x "$sim_test" ]; then
    printf 'Cannot find the simulator evidence test executable.\n' >&2
    exit 1
fi
verify_status=0
"$kova_ui" verify --fixtures "$repo_dir/conformance/fixtures" \
    --evidence "$build_dir/.kova-cache/ui-evidence.jsonl" \
    --host-binary "sim=$sim_test" \
    --require-hosts sim --format=json || verify_status=$?
help=$("$kova_ui" --help)
printf '%s\n' "$help" | grep -F 'usage: kova-ui <command>'
printf '%s\n' "$help" | grep -F 'verify  Verify RFC-0010/0011'
if [ "$test_status" -ne 0 ]; then
    exit "$test_status"
fi
exit "$verify_status"
