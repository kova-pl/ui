# Kova 编译器与 SDK Android 目标支持实测反馈

> 测试环境：Windows 11 x64 · `kova 0.5.0 (stage1 self-hosted)` (`nightly.202612242142`)  
> Android 环境：`D:\Android\Sdk` · `platforms/android-36` · `build-tools/36.0.0` · **NDK `30.0.16248370`**（`clang 21.0.0`, `r574158c`） · JDK `17.0.2` · Gradle `8.13`  
> 关联文档：[ANDROID_ARCHITECTURE.md](file:///D:/oss/kova-ui/docs/ANDROID_ARCHITECTURE.md) · [KOVA_COMPILER_SIZE_FEEDBACK.md](file:///D:/oss/kova-ui/docs/KOVA_COMPILER_SIZE_FEEDBACK.md)

---

## 一、 实测阻断事实（精确报错复现）

我们在本地安装了完整 Android SDK 36 与 NDK `30.0.16248370` 的环境中，对 `kova 0.5.0` 进行了最小探针验证，确认当前阻断 `.kova -> libkova_app.so`（`arm64-v8a` / `x86_64`）编译存在 **两层独立缺口**：

### 缺口 A：SDK 运行时归档缺失（`print-link-args`）
执行以下命令均立即返回 `E0000`：

```powershell
$env:KOVA_SDK_DIR = "D:\oss\kova-sdk-nightly-202612242142\kova-v0.0.0-nightly.202612242142-windows-x86_64"
kova print-link-args --target=aarch64-linux-android
kova print-link-args --target=aarch64-linux-android28
kova print-link-args --target=x86_64-linux-android
```

精确 stderr 输出：
```text
kova: error[E0000]: no SDK runtime for target aarch64-linux-android; select a host-compatible native or supported Wasm target
kova: error[E0000]: no SDK runtime for target aarch64-linux-android28; select a host-compatible native or supported Wasm target
kova: error[E0000]: no SDK runtime for target x86_64-linux-android; select a host-compatible native or supported Wasm target
```

### 缺口 B：LLVM 后端未注册 AArch64 目标（`--emit-obj` 与 `--shared`）
即便绕过链接阶段、仅要求编译最简单的纯函数 `pub fn kova_probe_add(a: i32, b: i32) -> i32 { return a + b }` 为目标文件，后端同样失败：

```powershell
kova build kova_android_probe.kova --target=aarch64-linux-android --emit-obj -o kova_android_probe.o
kova build kova_android_probe.kova --target=aarch64-linux-android --shared -o kova_android_probe.so
```

精确输出：
```text
kova_android_probe.kova: [BACKEND] create CGU (bridge status 3): No available targets are compatible with triple "aarch64-unknown-linux-android"
```

### 本地 SDK `lib/` 目录现状对照
检查 `D:\oss\kova-sdk-nightly-202612242142\...\lib\` 可见，**Kova 已经具备成熟的跨平台模块化运行时拆分能力**（`wasm32` / `wasm64` 均同时提供 PIC 与非 PIC 静态归档），但尚无 Android Bionic 子目录：

| 路径 | 内容与体积 | 备注 |
| :--- | :--- | :--- |
| `lib/libkova_rt.a` | `6,752,420 B` (~6.44 MiB) | 仅宿主 Windows 目标（含 364 KiB `.tls$`） |
| `lib/libkova_rt_compact.a` | `190,702 B` (~186.2 KiB) | 仅宿主 Windows 紧凑版 |
| `lib/libkova_rt_obs_stub.a` | `248,296 B` (~242.5 KiB) | 观测桩 |
| `lib/libkova_crypto_rt.a` | `862 B` | 加密运行时桩 |
| `lib/wasm32/*.a` / `lib/wasm64/*.a` | `core`、`micro`、`bytes`、`collections`、`err`、`json`、`math`、`task` 等（均含 `*_pic.a`） | 证明编译器已支持分模块 PIC 运行时，可直接复用该模式新增 `android-arm64-v8a` / `android-x86_64` |
| `lib/android/*` | **不存在** | 导致 `E0000` |

此外，CLI `kova build --help` 显示编译器前端已声明以下关键选项，方向完全正确，仅需打通 Android 后端与运行时：
- `--target=<triple>`
- `--emit-obj [--export-only]`
- `--shared`
- `--emit-c-header <path>`
- `-Os` / `-Oz` / `--opt=s|z`
- `--link-lib=<lib>`

---

## 二、 建议编译器与 SDK 团队推进的改进清单（按优先级排序）

### P0-1：LLVM 后端注册 `AArch64`（及 `X86`）目标并规范化 Android Triple
- **问题**：Windows 宿主发布的 `kova.exe` 仅初始化了宿主目标，传入 `aarch64-linux-android` 时在 `create CGU (bridge status 3)` 直接报 `No available targets are compatible with triple "aarch64-unknown-linux-android"`。
- **建议**：
  1. 在全平台 SDK 的 LLVM 桥接层启用 `LLVMInitializeAArch64Target*`（`arm64-v8a` 真机）与 `LLVMInitializeX86Target*`（`x86_64` 模拟器）；
  2. 统一接受带或不带 API 版本的 triple（如 `aarch64-linux-android` 与 `aarch64-linux-android28` / `aarch64-unknown-linux-android28`），在未显式指定 API level 时默认 `minSdk = 28`（与 `packaging/android` 一致）。

### P0-2：提供 Android Bionic 运行时静态归档（必须为 PIC）
- **建议**：参照现有 `lib/wasm32/*_pic.a` 模式，在 SDK 中随包分发：
  - `lib/android/arm64-v8a/libkova_rt_pic.a` 与 `libkova_rt_compact_pic.a`（`-fPIC`，针对 `aarch64-linux-android28`）
  - `lib/android/x86_64/libkova_rt_pic.a` 与 `libkova_rt_compact_pic.a`（`-fPIC`，针对 `x86_64-linux-android28`）
- **注意事项**：
  - 全部归档须链接 Bionic（`libc`、`libm`、`libdl`、`liblog`），不得依赖 glibc 专有符号（如 `execinfo.h` / `backtrace` / glibc 版本化符号）。
  - Android 共享库（`.so`）要求 `-fPIC`；若运行时包含手写汇编或栈切换协程（`stackful`），需同步验证 AArch64 `PAC`/`BTI` 兼容性及 16 字节栈对齐。

### P0-3：集成 NDK Clang 链接驱动（自动探测 `ANDROID_NDK_HOME`）
- **建议**：当 `--target` 为 `*-linux-android*` 时，链接驱动按以下优先级定位 NDK Clang：
  1. CLI `--ndk <path>`
  2. 环境变量 `ANDROID_NDK_HOME` / `ANDROID_NDK_ROOT`
  3. `ANDROID_HOME/ndk/<version>`（Windows 下对应 `<ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android28-clang.cmd`；macOS/Linux 为对应 `darwin-x86_64` / `linux-x86_64`）
- **附加要求**：兼容 NDK 27 / 28 / 30（本机实测 NDK `30.0.16248370` Clang `21.0.0` 可正常交叉编译 C11/C++20）。Windows 下调用 `.cmd` wrapper 时需正确处理路径空格与长命令行 `@response` 文件。

### P0-4：`--shared` 产出 Android `.so` 与 JNI 符号可见性控制
- **建议**：
  1. `--target=aarch64-linux-android28 --shared -o libkova_app.so` 默认传入 `-shared -Wl,-soname,libkova_app.so -fvisibility=hidden`，仅导出带导出标注的函数及 `JNI_OnLoad` / `Java_*` 符号（或提供 `--export-list` / `--version-script`）；
  2. 确保 `--emit-c-header` 同时生成稳定的 `extern "C"` ABI 声明，供 `src/ui_host/android/window_shell_android.cpp` 直接调用，无需手写易漂移的外部函数声明；
  3. 提供 `--emit-obj --export-only` 产出可直接交由 Gradle/CMake `add_library(... SHARED ...)` 与 `window_shell_android.cpp` 一起静态链接的 `*.o` 工作流，便于业务方统一使用 `packaging/android/CMakeLists.txt`。

### P1-1：Bionic TLS（`.tdata` / `.tbss`）与内存占用瘦身
- 我们在 [KOVA_COMPILER_SIZE_FEEDBACK.md](file:///D:/oss/kova-ui/docs/KOVA_COMPILER_SIZE_FEEDBACK.md) 中已实测 Windows `libkova_rt.a` 含固定 `364 KiB`（`0x5ADE4`）静态 `.tls$` 段。
- 在 Android Bionic 上，大块静态 TLS 会显著推高每个线程创建时的内存与加载开销，甚至触发旧版本动态链接器 TLS 槽限制。
- **建议**：将运行时大块线程局部缓存改为“单 `pthread_key_t` / 单指针 TLS + 懒分配”，Release 模式默认支持 `libkova_rt_compact_pic.a`。

### P1-2：APK `.so` 体积与死代码消除目标（`< 1.5 MiB` / ABI）
- `kova-ui` 通过 `KRT1` 复用系统 Skia，宿主 Kotlin/JNI 层已避开 ~15 MiB 引擎包体积。为保持整体 APK 极致轻量化，建议在 Android `--release` 默认启用：
  - `-Os` + `-ffunction-sections -fdata-sections`
  - `-Wl,--gc-sections` + `--icf=safe`（LLD）
  - 可选 `--strip-diagnostics`（移除调试路径字符串与观测桩）
- **目标**：典型业务应用（含 `kova-ui` 核心 + `KRT1` 桥接）单 ABI `libkova_app.so` stripped 后 **`< 1.5 MiB`**。

### P2-1：ELF `16 KB` 页对齐（Android 15+ / Google Play 要求）
- Android 15+ 及新设备逐步要求 64 位原生库满足 `16 KB` LOAD 段对齐。
- **建议**：在链接 `arm64-v8a` / `x86_64` 共享库时默认附加 `-Wl,-z,max-page-size=16384`，并在 SDK 自检中加入 `llvm-readelf -l` 校验。

---

## 三、 最小验证测试矩阵（供 SDK 团队回归）

| 用例编号 | 检查项 | 执行命令 / 断言 | 预期结果 |
| :---: | :--- | :--- | :--- |
| **T1** | `print-link-args` 目标识别 | `kova print-link-args --target=aarch64-linux-android28 --json` | 返回 `exit 0` 及 Bionic 库路径，不再报 `E0000` |
| **T2** | 纯 Kova `.o` 交叉编译（ARM64） | `kova build probe.kova --target=aarch64-linux-android28 --emit-obj -o probe.o` | 生成 `ELF64 AArch64` 可重定位目标文件，无 `bridge status 3` |
| **T3** | 共享库 `.so` 导出（ARM64 / x86_64） | `kova build app.kova --target=<triple> --shared --release -Os -o libkova_app.so` | 产出 `.so`；`llvm-nm -D` 仅含期望导出符号；`readelf -d` 仅依赖系统 `libc`/`libm`/`libdl`/`liblog` |
| **T4** | `16 KB` 页对齐 | `llvm-readelf -l libkova_app.so` | 所有 `PT_LOAD` 段 `Align >= 0x4000` |
| **T5** | 体积与 TLS 审计 | `llvm-size` / `llvm-readelf -S libkova_app.so` | Stripped 体积 `< 1.5 MiB`；`.tdata + .tbss < 4 KiB` |
| **T6** | 与 `kova-ui` C++ 宿主联编 | 将 `libkova_app.so` / `app.o` 接入 `packaging/android/CMakeLists.txt` | Gradle `:assembleRelease` 生成含 `arm64-v8a` 与 `x86_64` 的 AAR |
| **T7** | 跨语言黄金向量真机校验 | 调用导出的 `build_golden_krt1()` 喂给 `KovaTapeDecoder` | 输出精确 155 字节，通过 `KovaTapeRendererTest` 与真机渲染冒烟 |

---

## 四、 当前仓库的解耦推进策略

在 Kova SDK 完成上述 P0-1 ~ P0-4 之前，`kova-ui` **并未停滞等待**，而是通过冻结 `KRT1` / `KAI1` 线协议将三层完全解耦并提前完成本地实证：
1. **C++ 宿主与协议层**：`include/kova/pal/kova_android_tape_wire.h` 与 `src/ui_host/android/window_shell_android.cpp` 已可使用本机 NDK `30.0.16248370` 交叉编译至 `aarch64-linux-android28` 与 `x86_64-linux-android28`，并通过宿主 CTest 验证。
2. **Kotlin 系统 Skia 宿主层**：`KovaTapeDecoder`、`KovaTapeRenderer`、`KovaSurfaceView`、`KovaImeInputConnection`、`KovaHostActivity` 可在本地通过 Gradle 8.13 + JDK 17 完成编译与 JVM JUnit 回归。
3. **纯 Kova 业务与 `KRT1` 编解码层**：在 Windows MSVC 环境下使用现有 `kova 0.5.0` 全量验证 `mobile.kova`、`android_tape.kova` 与交互式桌面 Android 15 模拟器预览。

一旦 Kova SDK 补齐 Android 目标，只需将纯 Kova 入口编成 `libkova_app.so` 并接入 `AndroidTapeShell::submit_tape`，即可直接贯通真机端到端渲染。
