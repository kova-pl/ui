# Kovar Android AAR

From the repository root, with JDK 17, Android SDK 36, CMake 3.22.1, and
Gradle 8.13 or later installed:

```sh
export ANDROID_HOME="$HOME/Library/Android/sdk"
/opt/homebrew/bin/gradle -p packaging/android :assembleRelease
/opt/homebrew/bin/gradle -p packaging/android :assembleRelease -PkovarNdkVersion=28.2.13676358
```

The default NDK is `27.2.12479018`. The output is
`packaging/android/build/outputs/aar/kovar-android-release.aar`, with arm64-v8a
and x86_64 JNI libraries and a Prefab module named `kovar_android`. Applications
using the AAR directly should also declare
`com.google.android.material:material:1.13.0`. When including the Gradle project,
this dependency is transitive. To run the Android tests on an API 28+ device
or emulator, run `gradle -p packaging/android :connectedDebugAndroidTest`.

Add a `KovarView` to an Activity, then call `attach_android_view` from the
app's JNI entry point to embed a C++ renderer. Use the host's `measure_text`
through a `ui::TextMeasure` callback on the layout thread. Mount submissions
use one direct buffer per frame. The mounter prepares changed text on the
submitting thread, then posts commands and prepared layouts to the main
looper in submission order. Kotlin code can also submit a sealed direct
`KMB1` buffer through `KovarView.mountBatch`. Bounds, type sizes, and scroll
offsets are in physical pixels. Read a typed native view through
`KovarView.hatch` on the UI thread and use `onInput` and `onPress` to connect
human input to the engine. Use the `SurfaceHolder` from `gpuView` on API 28
or `present(HardwareBuffer)` on API 29 and later. Buffer producers own their
buffer reference and the original acquire-fence descriptor.

Native consumers using either of the supported NDKs should compile with
`-fexperimental-library` for libc++'s C++20 stop tokens. The standalone AAR
ships the mounter, measurement, confirmation UI, and JNI bindings.
`AndroidAgentBridge` uses the same native policy engine as SimWindow. Link it
from the embedding Kovar engine, or include it in the AAR with
`-PkovarIcuRoot=/path/to/icu`. That directory must contain PIC static ICU
installations for both ABIs, each with its own `include` and `lib` directories
and the static ICU data archive. For `kovar ui package --target android`, pass
the same setting through the `ORG_GRADLE_PROJECT_kovarIcuRoot` environment
variable. Run agent requests that can prompt for confirmation on an engine thread.

To check the JNI and host C++ sources directly without Gradle:

```sh
for ndk in 27.2.12479018 28.2.13676358; do
  "$ANDROID_HOME/ndk/$ndk/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android28-clang++" \
    -std=c++20 -fexperimental-library -D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__ \
    -Werror=unguarded-availability -Iinclude -fsyntax-only \
    src/ui_host/android/android_host.cpp src/ui_host/android/android_jni.cpp
done
```
