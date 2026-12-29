# Kova 编译器与运行时二进制体积实测分析及优化建议

> 测试环境：Windows 11 x64 · `kova 0.5.0 (stage1 self-hosted)` (`nightly.202612242142`) · MSVC 14.44 · `lld-link /OPT:REF /OPT:ICF`  
> 测试样本：5 个基于 `kova-ui` 的原生桌面单文件应用（零外部 `.dll`）

---

## 一、 5 个真实原生应用的 PE 段体积实测解剖

使用 `dumpbin /headers` 实测 5 个已发布 `.exe` 的物理磁盘占用（优化前基线）：

| 应用 | 总大小 | `.text`（机器码） | `.tls`（线程局部静态区） | `.rdata` + `.data` | `.pdata` | 备注 |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `kova-office.exe`（Wave 0 无 UI） | **751.5 KiB** | 246.5 KiB | **364.0 KiB（48.4%）** | 127.0 KiB | 10.0 KiB | 仅 Kova 运行时 + C11 OPC PAL |
| `kova-notes.exe`（完整 GUI） | **1.60 MiB** | 1,070.5 KiB | **364.0 KiB（22.2%）** | 180.5 KiB | 17.5 KiB | + Direct2D/DWrite + 块编辑器 |
| `kova-files.exe`（完整 GUI） | **1.79 MiB** | 1,262.5 KiB | **364.0 KiB（19.8%）** | 188.5 KiB | 18.5 KiB | + 双栏/拖放/剪贴板/7z 插件 |
| `kova-task.exe`（完整 GUI） | **2.03 MiB** | 1,505.0 KiB | **364.0 KiB（17.6%）** | 183.0 KiB | 18.0 KiB | + 实时曲线/端口/RestartManager |
| `kova-terminal-desktop.exe` | **4.14 MiB** | 3,586.0 KiB | **364.0 KiB（8.6%）** | 259.0 KiB | 24.0 KiB | + VT/PTY/SSH/Mux/MonoGrid |

> 横向对比：当前未做极限裁剪的 Kova 桌面应用（1.6–4.1 MiB）已经比 Rust GPUI（15–45 MiB）小约 10 倍，比 Electron（150+ MiB）小约 100 倍；但拆开 PE 段后可以看到**仍有 40%–65% 的明确裁剪空间**，可把完整桌面 GUI 应用压入 **`550 KiB – 1.1 MiB`** 区间。

---

## 二、 需要 Kova 编译器与运行时配合的 5 项高价值优化（按 ROI 排序）

### P0-1：消除 `libkova_rt.a` 中固定占盘 **364 KiB（`0x5ADE4`）的 `.tls$` 段**
- **实测证据**：在 `libkova_rt.a`（`6.75 MiB`）中存在 `0x5ADE4` 字节的 `.tls$` 段，导致**每一个 Windows Kova `.exe` 无论多小，磁盘上都强制背负 364 KiB 的静态 TLS 数据**（在 `kova-office` Wave 0 里占近一半体积）。
- **根因**：Windows PE 格式不支持像 `.bss` 那样只占虚拟地址不占磁盘的 TLS 零页——任何静态大尺寸 `thread_local` 缓冲区（例如线程局部 Arena/Slab/Trace/Scratch 数组）都会把全零字节实打实写进 `.exe` 文件。
- **建议方案**：
  1. 将运行时内部的大块 TLS 静态数组改为 **单个 TLS 指针 + 首次访问懒分配**（`VirtualAlloc` / `malloc`），仅在线程销毁回调释放；
  2. 同时让 `kova build --release` 支持按需切换或自动选择 SDK 已内置的 `libkova_rt_compact.a`（仅 `190 KiB`），而非总是全量拉入 `libkova_rt.a`（`6.75 MiB`）。
- **预期收益**：**全生态所有 Windows `.exe` 立刻无痛直降 ~360 KiB**。

### P0-2：Kova LLVM 后端支持 `--opt-size`（`-Os` / `-Oz`）与函数级 COMDAT（`-ffunction-sections` / `-fdata-sections`）
- **实测证据**：`kova-notes` 全部业务源码约 3,800 行，`.text` 却达到 `1.07 MiB`；`kova-terminal-desktop` 的 `.text` 达到 `3.58 MiB`。
- **根因**：
  1. 若 Kova 产出的 `.obj` 未开启函数级/数据级 COMDAT 分段，链接器即便传入 `/OPT:REF /OPT:ICF`，也无法对单个 Kova 模块内部未被调用的辅助函数做死代码消除（DCE）和等价代码折叠（ICF）；
  2. 桌面 UI 大量代码属于事件分发与布局拼装，`-O2/-O3` 激进内联反而导致代码膨胀且降低 I-Cache 命中率。
- **建议方案**：
  1. `kova build --release` 默认对 Kova LLVM IR 启用 `-ffunction-sections` 与 `-fdata-sections`；
  2. 新增 `kova build --release --size`（或 `opt_level = "s" | "z"`），在 LLVM Pass 管线开启 `-Os/-Oz` + `MergeFunctions` + ThinLTO，让 `lld-link /OPT:REF /OPT:ICF` 彻底折叠跨模块相同机器码。
- **预期收益**：`.text` 体积预计下降 **30%–45%**（`kova-notes` 可再省 `350–480 KiB`，`terminal` 可省 `1.0–1.5 MiB`）。

### P1-1：泛型单态化去重（Polymorphization / Type-Erased Core）
- **现象**：`Vec[T]`、`Option[T]`、`Result[T, E]`、`ModelHost[T]`、`Selection[K]` 等常用泛型在每个应用里会被实例化几十上百次，每份都独立生成完整的 `push` / `grow` / `reserve` / `drop` 机器码。
- **建议方案**：将与元素类型无关的容量增长、内存搬移与指针型元素操作下沉到基于 `(elem_size, elem_align)` 的非泛型公共核心，或通过 LLVM `MergeFunctions` + `/OPT:ICF` 自动合并同布局（如所有 `i64`/`u64`/指针）的实例化体。
- **预期收益**：对重泛型 UI / 状态机应用减少 **15%–25%** `.text`。

### P1-2：Release 模式剥离观测桩与冗余 Panic 路径元数据
- **现象**：SDK 中同时存在 `libkova_rt_obs_stub.a`（`248 KiB`）与完整运行时符号，且部分 Debug Directories / 源码文件路径字符串仍保留在 Release 二进制的 `.rdata` 中。
- **建议方案**：
  1. 提供 `--strip-diagnostics` / `--panic=abort-minimal` 模式，将冗长的完整绝对路径+字段名诊断字符串折叠为短错误码或可外置 `.kova_sym` 映射；
  2. `--release` 默认不携带未使用的观测（`obs`）/ 性能采样（`trace`）符号与 PE Debug Directory。
- **预期收益**：减少 **60–150 KiB** `.rdata` + `.text`。

### P2-1：Windows CRT 链接策略可选（`/MT` 静态 vs 系统 `ucrtbase.dll`）
- **现状**：目前应用与 PAL 均以 `/MT` 全量静态链接 MSVC CRT 与 UCRT，约增加 `150–250 KiB`。
- **建议方案**：Windows 10/11 全版本已内置系统级 `ucrtbase.dll`（无需额外分发 VC++ Redistributable）。建议 `kova build` 提供 `--crt=system-ucrt` 选项，在保持“零第三方 DLL 单文件分发”的前提下复用系统 `ucrtbase.dll`。
- **预期收益**：每个 `.exe` 再省 **150–220 KiB**。

---

## 三、 复现测量命令（Windows）

```powershell
# 查看 PE 各段物理大小（重点关注 .text 与 .tls）
dumpbin /headers kova-out\bin\kova-notes.exe | Select-String -Pattern "SECTION HEADER|name|size of raw data|virtual size"

# 检查 libkova_rt.a 中 .tls$ 大小
dumpbin /headers <KOVA_SDK>\lib\libkova_rt.a | Select-String -Pattern "\.tls"
```

---

## 四、 控制变量实测验证（证明 85%–90% 体积瓶颈在 Kova 编译器/运行时）

我们对全部 C/C++ PAL 与 `kova_window_shell.lib` 开启 `/O1 /Gy /Gw /Zc:inline /GR-` 并消除各应用重复编译 `render_pal_d2d.cpp` 后重编了全部 4 个桌面应用：

- `kova_window_shell.lib`（静态归档本体）：`1,657,276 bytes` → **`580,178 bytes`（-65.0% / -1.08 MB）**；
- 最终链接产出的 `.exe`（叠加了 `OP_DRAW_IMAGE` / DirectWrite Rich / `CF_HTML` 剪贴板新能力后）：
  - `kova-notes.exe`：`1,675,776` → `1,676,800`（`+0.1%`）
  - `kova-files.exe`：`1,881,600` → `1,884,672`（`+0.2%`）
  - `kova-task.exe`：`2,123,776` → `2,133,504`（`+0.5%`）
  - `kova-terminal-desktop.exe`：`4,339,712` → `4,330,496`（`-0.2%`）

**实证结论**：在已有 `/OPT:REF /OPT:ICF` 下，C/C++ Win32 Shell + Direct2D 渲染层最终被链接进 `.exe` 的体积本就非常克制（约 150–220 KiB）；**最终 `.exe` 85%–90% 的体积几乎全部来自 Kova 自身代码生成（`.text` 泛型单态化 / 缺少 `-Os` 与函数级 COMDAT）以及 `libkova_rt.a` 固定的 `364 KiB` `.tls$` 段**。因此真正能把 Kova 桌面应用打进 **1 MiB 以内** 的杠杆 100% 在上述 **P0-1 / P0-2 / P1-1** 编译器与运行时侧优化。
