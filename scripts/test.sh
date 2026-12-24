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

if [ -z "$compiler" ]; then
    echo "Set KOVA_BIN or put kova on PATH." >&2
    exit 1
fi
cd "$repo_dir"
export KOVA_BIN="$compiler"
export PATH="$(dirname "$compiler"):$PATH"
"$compiler" build --release
python3 scripts/check_decpp_budget.py --strict
ctest --test-dir build -C Debug --output-on-failure --no-tests=error
./kova-out/bin/kova-ui verify --fixtures conformance/fixtures \
    --evidence build/.kova-cache/ui-evidence.jsonl \
    --host-binary sim=kova-out/bin/kova_ui_sim --require-hosts sim --format=json
