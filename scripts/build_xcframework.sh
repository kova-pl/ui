#!/bin/bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
if [[ $# -gt 1 ]]; then
    echo "Usage: $0 [OUTPUT.xcframework]" >&2
    exit 2
fi
output=${1:-"$root/build/KovaAppleHost.xcframework"}
if [[ "$output" != *.xcframework ]]; then
    echo "Output must end in .xcframework" >&2
    exit 2
fi
mkdir -p "$(dirname "$output")"
parent=$(cd "$(dirname "$output")" && pwd)
output="$parent/$(basename "$output")"
if [[ -e "$output" || -L "$output" ]]; then
    echo "Output already exists: $output" >&2
    exit 1
fi
stage=$(mktemp -d "$parent/.kova-xcframework.XXXXXX")
trap 'rm -rf "$stage"' EXIT

build_slice() {
    local sdk=$1 host=$2 platform=$3
    shift 3
    local dir="$stage/$sdk"
    local arch triple sysroot
    local archives=()
    sysroot=$(xcrun --sdk "$sdk" --show-sdk-path)
    echo "Building $sdk using $(basename "$sysroot") ($*)"
    mkdir -p "$dir/headers/kova/"{ui,ui_host,view_backend}
    cp "$root/include/kova/ui/"{layout_pipeline,mount_batch}.hpp "$dir/headers/kova/ui/"
    cp "$root/include/kova/view_backend/view_hir.hpp" "$dir/headers/kova/view_backend/"
    cp "$root/include/kova/ui_host/"{apple_common,"${host}_host"}.hpp "$dir/headers/kova/ui_host/"

    for arch in "$@"; do
        triple="$arch-apple-$platform"
        mkdir -p "$dir/$arch"
        local flags=(-target "$triple" -isysroot "$sysroot" -std=c++20 -fobjc-arc -O2 -DNDEBUG
                     -I "$root/include")
        xcrun --sdk "$sdk" clang++ "${flags[@]}" -c "$root/src/ui_host/apple_common/apple_common.mm" \
            -o "$dir/$arch/apple_common.o"
        xcrun --sdk "$sdk" clang++ "${flags[@]}" -c "$root/src/ui_host/$host/${host}_host.mm" \
            -o "$dir/$arch/host.o"
        xcrun --sdk "$sdk" libtool -static -o "$dir/$arch/libKovaAppleHost.a" \
            "$dir/$arch/apple_common.o" "$dir/$arch/host.o"
        archives+=("$dir/$arch/libKovaAppleHost.a")
    done

    if [[ ${#archives[@]} == 1 ]]; then
        cp "${archives[0]}" "$dir/libKovaAppleHost.a"
    else
        xcrun --sdk "$sdk" lipo -create "${archives[@]}" -output "$dir/libKovaAppleHost.a"
    fi
    python3 "$root/scripts/inspect_public_api.py" --sdk "$sdk" "$dir/libKovaAppleHost.a"
}

build_slice iphoneos ios ios16.0 arm64
build_slice iphonesimulator ios ios16.0-simulator arm64 x86_64
build_slice macosx macos macos14.0 arm64 x86_64

package_args=()
for sdk in iphoneos iphonesimulator macosx; do
    package_args+=(-library "$stage/$sdk/libKovaAppleHost.a" -headers "$stage/$sdk/headers")
done
xcodebuild -create-xcframework "${package_args[@]}" -output "$stage/KovaAppleHost.xcframework"
mv "$stage/KovaAppleHost.xcframework" "$output"
echo "$output"
