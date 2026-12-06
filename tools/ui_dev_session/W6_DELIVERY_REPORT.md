# UI W6 端到端验收与交付报告（KOV-629）

- **工单**：`KOV-629`（`[UI W6] 完成双 worktree、前台无干扰与干净启动验收`）
- **遵循裁决**：`ADR-UIR-10`（`KOV-623`）
- **签收平台与客户端组合**：Linux GTK `3.24.38` / X11 (`DISPLAY=:1`, `window_server_required`) × `kova-agent-cdp-client@1.0.0` × `raw_cdp_wire@1.3`

## 1. 验收覆盖项与结果

| 编号 | 验收场景 | 验证机制 | 结果 |
| :--- | :--- | :--- | :--- |
| `C1` / `C2` | 端口预占与双 Worktree 同名应用（`kova_workbench`）并发 | Bind-First 随机空闲端口绑定 + 独立 `RunNamespace`（Profile/Prefs/SQLite/IPC 物理隔离） | **通过** |
| `C3` | 单实例启动崩溃、LKG 回退与故障证据索引 | `wt_alpha` 注入启动崩溃自动回退 `bld_alpha_v1` 并写入失败索引，`wt_beta` 零中断 | **通过** |
| `C4` | 陈旧 Manifest 与 PID 复用拒杀 | `verify_instance_ownership` 校验 `(pid, start_time_ns, run_token)` 拒绝误连误杀 | **通过** |
| `C5` | 慢消费者缺失 ACK 背压与显式截图保障 | `maxInFlightFrames=2` 严格封顶队列，同时 `Page.captureScreenshot` 正常返回 | **通过** |
| `C6` | 布局变更导致按钮移动重定位 | `BoundedReplayRunner` 按精确 `(template_id, instance_id)` 重锚定，零盲点旧坐标、零相似按钮猜测 | **通过** |
| `C7` | 持续动画与过时构建屏障保护 | `FrameObservationBarrier` 在目标构建首帧提交即返回，`exact_build` 过时请求明确返回 `superseded`（`wrong_build_screenshots == 0`） | **通过** |
| `C8` | 双 Worktree 最终独立干净冷启动复验与不可变证据包 | `clean_restart` + `BoundedReplayRunner` + `verify_evidence_bundle`（SHA-256 完整性与像素差异校验） | **通过** |
| `C9` | 退出后资源清理收敛与人类前台无干扰 | 退出后残留监听端口与 `run-manifest.json` 均为 `0`；人类前台输入、剪贴板与全局鼠标位置（`drift = 0 px`）全程零干扰 | **通过** |

## 2. 实测支持与边界矩阵

- **已签收首版组合**：`linux_gtk3_x11` + `kova-agent-cdp-client@1.0.0` / `raw_cdp_wire@1.3` + 分层 `StateSchema` 保留 / `Fixture` 受限交互重放 + `FrameObservationBarrier` + `EvidenceBundle`（建议默认全速并发 `2` 实例）。
- **明确限制与待补测项**：
  - `macos_appkit`：保持 `pending_macos_hardware_run`（待 macOS 物理图形会话补测 `KOV-605` / `KOV-606`）；
  - 浏览器专属能力：`full_browser_compatible: false`，`Runtime.evaluate` / Playwright 高阶 V8 Locator / `CSS.*` / HTTP `Page.navigate` 明确不支持；
  - 动态函数替换：待 `KOV-630`（`UIR-05`）实证通过前默认关闭。
