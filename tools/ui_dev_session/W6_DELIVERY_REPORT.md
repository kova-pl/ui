# UI W6 双 Worktree 并发端到端验收与交付报告（KOV-629）

- **工单**：`KOV-629`（`[UI W6] 完成双 worktree、前台无干扰与干净启动验收`）
- **遵循裁决**：`ADR-UIR-10`（`KOV-623`）与 `UIR-07`（`KOV-620`）
- **实测签收宿主与客户端组合**：
  - Linux 原生开发宿主：`kova_ui_dev_host`（`gtk4`）× `ubuntu-24.04`
  - macOS 原生开发宿主：`kova_ui_dev_host`（`macos_appkit`，`MacOsActivationPolicy::Accessory` 非抢焦点面板）× `macos-26`
  - 客户端与传输协议：`PinnedAgentCdpClient@1.0.0` × `raw_cdp_wire@1.3`（RFC 6455 WebSocket）

## 1. 端到端验收覆盖项与结果（`C1`–`C9`）

| 编号 | 验收场景 | 验证机制 | 结果 |
| :--- | :--- | :--- | :--- |
| `C1` / `C2` | 预占端口避让与双 Worktree 同名应用（`kova_workbench`）并发隔离 | Bind-First 随机空闲端口分配 + 独立 `RunNamespace`（Profile / 缓存 / 锁 / IPC 物理隔离），并发交替点击、输入、截图与重连零串扰 | **通过** |
| `C3` | 单实例启动崩溃注入、LKG 自动回退与故障证据索引 | `wt_alpha` 注入启动失败自动回退 `bld_alpha_v1`（`fellBackToLkg = true`）并由 `index_failure_points` 检出失败证据包；兄弟实例 `wt_beta` 全程零中断 | **通过** |
| `C4` | 陈旧 Manifest 与 PID 复用拒连拒杀 | 构造指向存活 `wt_beta` PID 的旧时间戳伪造 Manifest，`verify_instance_ownership` 与 `resource_budget_reaper` 均准确识别 `skipped_pid_reused` 并拒绝发信号 | **通过** |
| `C5` | 慢消费者缺失 ACK 有界背压与显式截图保障 | `Page.startScreencast(maxUnackedFrames=2)` 在未发送 ACK 时严格将未确认帧封顶在 `<= 2` 并触发合并（`backpressureCoalesced > 0`），同时并发 `Page.captureScreenshot` 正常返回 | **通过** |
| `C6` | 布局变更导致按钮位移（`+28 px`）精确身份重定位 | `KovaDev.applyIncrementalRefresh` 插入顶部横幅触发按钮下移，`BoundedReplayRunner` 按精确 `(template_id, instance_id)` 重锚定点击，零盲点旧坐标、零相似按钮猜测 | **通过** |
| `C7` | 持续动画连发构建与过时构建屏障保护 | `KovaDev.publishBuildBatch` 连发中间构建与目标构建，`exact_build` 查询已淘汰中间构建明确返回 `SUPERSEDED`（`wrong_build_screenshots == 0`），查询目标构建首帧即就绪 | **通过** |
| `C8` | 双 Worktree 最终独立干净冷启动重放复验与不可变证据包 | `wt_alpha` 与 `wt_beta` 分别执行 `clean_restart` + `BoundedReplayRunner` 受限重放 + `verify_and_save_evidence`（SHA-256 完整性与 `diff_evidence_bundles` 像素/语义差异校验） | **通过** |
| `C9` | 退出后资源收敛与人类前台零干扰 | `stop()` 定向清理后残留活动实例与 `run-manifest.json` 均为 `0`；前台连续输入、剪贴板哨兵与指针漂移（`0 px`）、焦点抢占（`0` 次）全程无干扰 | **通过** |

## 2. 诚实能力与边界声明

- **已实测签收组合**：`linux_gtk4`（`ubuntu-24.04`）与 `macos_appkit`（`macos-26`）双平台原生 `kova_ui_dev_host` + `PinnedAgentCdpClient@1.0.0` + `KovaDev.applyIncrementalRefresh` 按键增量刷新 + `BoundedReplayRunner` 场景恢复与受限交互重放 + `KovaDev.waitForFrameBarrier` + 不可变 `EvidenceBundle`（建议默认并发度：`2` 个独立 worktree 实例）。
- **明确非目标与边界**：
  - `full_browser_compatible = false`：不伪装完整 Chromium 浏览器协议；
  - `Runtime.evaluate` / `Runtime.callFunctionOn` / Playwright V8 高阶脚本选择器：明确返回 `unsupported_capability`，绝不将 JavaScript 字符串伪解释为 Kova 代码；
  - 同 ABI 动态函数级热替换：在 `UIR-05` 独立验证准入前保持默认关闭（`verifiedFunctionPatchEnabled = false`），不宣称亚毫秒编译即出帧。
