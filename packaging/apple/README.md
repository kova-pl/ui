# Kova Apple host SDK

Run `scripts/build_xcframework.sh` on a Mac with Xcode and Python 3.9 or later. It creates
`build/KovaAppleHost.xcframework` by default and accepts a different output path. The script
builds and checks these static-library variants against the active Xcode SDKs.
[Apple’s XCFramework packaging guide](https://developer.apple.com/documentation/xcode/creating-a-multi-platform-binary-framework-bundle)

| Variant | Architectures | Deployment target |
| --- | --- | --- |
| iOS and iPadOS device | arm64 | 16.0 |
| iOS and iPadOS Simulator | arm64, x86_64 | 16.0 |
| macOS | arm64, x86_64 | 14.0 |

Add the XCFramework to your target as a static dependency. In an Objective-C++ translation
unit, include `kova/ui_host/ios_host.hpp` or `kova/ui_host/macos_host.hpp` and use C++20.
Link Foundation, CoreText, CoreGraphics, ImageIO, and QuartzCore on both platforms. Add UIKit
and IOSurface for iOS or Cocoa for macOS. The bundle includes the host and its shared
Apple code. Build the separate Kova UI engine if your app needs to produce MountBatch
messages with `LayoutPipeline`.

For UIKit, retain an `IosNativeHost` on the main thread and set its
`navigation_controller()` as the window root view controller or embed it with
`attach_to_controller()`. Use `tab_bar()` to configure the optional lower bar and
`present_sheet()` to present a content view controller. For guarded agent actions, a
synchronous `confirm` callback can approve an invocation. By default the bridge presents
a UIKit alert and returns `approval_denied` for that invocation, matching the Mac bridge.
Use `authorize_expect` to check existing authorization for assertions.

## Verification

Build and run the macOS suite and public SDK gate with CMake and CTest.

```sh
cmake -S . -B build/apple-mac
cmake --build build/apple-mac --target kova_ui_host_macos_tests inspect-public-api
ctest --test-dir build/apple-mac -R 'kova_ui_host_macos_tests|inspect-public-api' --output-on-failure
```

For UIKit tests, pass a booted iPhone or iPad simulator's UDID to `KOVA_IOS_SIMULATOR`.

```sh
cmake -S . -B build/apple-sim -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT="$(xcrun --sdk iphonesimulator --show-sdk-path)" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DKOVA_IOS_SIMULATOR="$SIMULATOR_UDID"
cmake --build build/apple-sim --target kova_ui_host_ios_tests inspect-public-api
ctest --test-dir build/apple-sim --output-on-failure
```

The SDK gate checks Apple host sources and headers for private name patterns and dynamic
selector, KVC, and symbol lookup. It checks Mach-O imports and selector references with
`nm` and `otool`, compiles the source against the public SDK, and force-links each archive
slice using public framework link flags. The packaging script runs the gate on the
archives it distributes.

Host methods are identified by their full selectors in the compiled Objective-C
metadata. C imports supplied by the application engine must have both a direct
declaration in the public scene ABI and a definition. Desktop CMake checks
the selected architecture in the built engine archive. When packaging only
the host, the gate checks the matching public Kova `@export` declarations
instead. Apple framework imports and C++ symbols must resolve at link time.
