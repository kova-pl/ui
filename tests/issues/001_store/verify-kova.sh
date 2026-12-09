#!/usr/bin/env bash
set -euo pipefail

compiler="${1:-${KOVA_BIN:-kova}}"
runtime="${2:-}"
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
staging="$(mktemp -d "${TMPDIR:-/tmp}/kova-store.XXXXXX")"
trap 'rm -rf -- "$staging"' EXIT

# Stage-1 kova links against the native UI runtime archive. Link the Kova runtime for Store's native
# graph identity calls. A prebuilt libkova_ui_runtime.a can be passed as $2.
if [[ -z "$runtime" ]]; then
    cmake -S "$repo_root" -B "$staging/build" -DBUILD_TESTING=OFF \
        -DKOVA_UI_KOVA_BIN= -DCMAKE_ARCHIVE_OUTPUT_DIRECTORY="$staging/lib"
    cmake --build "$staging/build" --target kova_ui_runtime
    runtime="$staging/lib/libkova_ui_runtime.a"
fi

# Stage-1 kova resolves imported modules by their .keel filenames. Preserve
# the source bytes under that suffix in the temporary import tree.
while IFS= read -r -d '' source; do
    relative="${source#"$repo_root"/}"
    module="$staging/${relative%.kova}.keel"
    mkdir -p "$(dirname "$module")"
    cp "$source" "$module"
done < <(find "$repo_root/x/ui" -type f -name '*.kova' -print0)

fixtures="$staging/tests/issues/001_store"
mkdir -p "$fixtures"
for name in projections keyed_rows grid flex; do
    fixture="$fixtures/$name.kova"
    cp "$repo_root/tests/issues/001_store/$name.kova" "$fixture"
    "$compiler" check "$fixture"
    "$compiler" run "$fixture" "--link-lib=$runtime"
    "$compiler" run "$fixture" --sanitize=mem "--link-lib=$runtime"
    printf '%s passed check, run, and run --sanitize=mem\n' "$name"
done
