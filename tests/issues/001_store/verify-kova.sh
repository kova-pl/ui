#!/usr/bin/env bash
set -euo pipefail

compiler="${1:-${KOVA_BIN:-kova}}"
runtime="${2:-}"
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
staging="$(mktemp -d "${TMPDIR:-/tmp}/kova-store.XXXXXX")"
trap 'rm -rf -- "$staging"' EXIT

# Resolve the Kova runtime archive from an explicit argument, KOVA_SDK_DIR, or the
# setup-kova SDK directory containing the compiler binary.
if [[ -z "$runtime" ]]; then
    sdk_dir="${KOVA_SDK_DIR:-}"
    if [[ -z "$sdk_dir" ]]; then
        compiler_path="$(command -v "$compiler" 2>/dev/null || printf '%s' "$compiler")"
        sdk_dir="$(cd "$(dirname "$compiler_path")/.." && pwd)"
    fi
    for candidate in "$sdk_dir/lib/libkova_rt.a" "$sdk_dir/lib/libkeel_rt.a"; do
        if [[ -f "$candidate" ]]; then
            runtime="$candidate"
            break
        fi
    done
    if [[ -z "$runtime" ]]; then
        echo "error: could not locate libkova_rt.a or libkeel_rt.a in KOVA_SDK_DIR ($sdk_dir)" >&2
        exit 1
    fi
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
    link_args=("--link-lib=$runtime")
    sdk_lib_dir="$(dirname "$runtime")"
    for core_candidate in "$sdk_lib_dir/libkova_rt_core.a" "$sdk_lib_dir/libkeel_rt_core.a"; do
        if [[ -f "$core_candidate" ]]; then
            link_args+=("--link-lib=$core_candidate" "--link-lib=$runtime")
            break
        fi
    done
    "$compiler" check "$fixture"
    "$compiler" run "$fixture" "${link_args[@]}"
    "$compiler" run "$fixture" --sanitize=mem "${link_args[@]}"
    printf '%s passed check, run, and run --sanitize=mem\n' "$name"
done
