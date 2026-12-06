# ADR-UIR-08：多 Worktree UI 循环隔离、前台无干扰与资源争用裁决

- **工单**：`KOV-621`（`[UIR-08 · 实验] 验证多 worktree UI 循环的隔离与资源争用`）
- **裁决状态**：**采用**（采用每实例独立 `RunNamespace` / Bind-First 端点 + 非抢焦点后台窗口 + Screencast 有界背压 + 对接 `KOV-355` `C-lock` 预算信封的动态准入建议：默认全速 `2` 实例、降采样上限 `4` 实例、超预算排队/显式拒绝）
- **实测环境**：Linux `6.12.105+` x86_64 · Python `3.11.2` · GTK `3.24.38` · X11 `DISPLAY=:1`（`KOV-355` 全机协调器处于 `In Review`，通过 `C-lock` 预算票据契约接口对接；`macos_appkit`：`pending_macos_hardware_run`）
- **原始数据**：`results_uir08.v1.json`、`experiment_uir08.py`

## 1. 独占 vs 共享资源矩阵

| 资源类别 | 隔离模式 | 强制机制 |
| :--- | :--- | :--- |
| 源码树与节点源码溯源 | 每 `worktree` 独占 | `compute_worktree_id(realpath)` + `DomAxAdapter.SourceProvenance` |
| Profile / 偏好 / SQLite / 临时文件 / 日志 / IPC | 每 `run` 独占 | `allocate_run_namespace`（`<state_root>/<wt_id>/<app>/<run_id>/*`） |
| CDP HTTP Discovery 与 WebSocket 端点 | 每 `run` Bind-First 独占 | `socket.bind(("127.0.0.1", 0))` 成功后才原子发布 `run-manifest.json` |
| 后台原生窗口表面 | 每 `target` 独占且禁抢焦点 | `Gtk.Window(accept_focus=False, focus_on_map=False)` + 独立窗口像素读回 |
| 不可变构建工件（CAS） | 跨实例只读共享 | `bld_<sha256>` 内容寻址只读缓存；源码定位仍回指各自 `worktree_root` |
| 图形服务 / CPU / 内存预算 | 预算受控共享 | 对接 `KOV-355` `C-lock` 票据接口（全速准入 / 流采样降频 / 排队或拒绝） |

## 2. 1 / 2 / 4 实例并发吞吐、尾延迟与前台无干扰曲线

| 并发实例数 `N` | 总闭环操作数 | 吞吐（ops/s） | 闭环 `p50`（ms） | 闭环 `p95`（ms） | 跨 Worktree 污染数 | 前台全局鼠标漂移（px） | 剪贴板与前台输入完整性 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `1` | `4` | `25.89` | `34.598` | `53.638` | `0` | `0` | `100%` 完好 |
| `2` | `8` | `27.66` | `30.208` | `55.628` | `0` | `0` | `100%` 完好 |
| `4` | `16` | `28.01` | `30.484` | `53.603` | `0` | `0` | `100%` 完好 |

## 3. 五类故障与争用注入结果

- **F1 端口预占与同名应用并发**：Bind-First 自动避让占用端口，双实例端口零冲突（通过）。
- **F2 单实例退出/崩溃定向清理**：仅清理所属 `run_id` manifest 与监听套接字，兄弟 worktree 实例 100% 存活（通过）。
- **F3 陈旧 Manifest 与 PID 复用伪造**：`verify_instance_ownership` 校验 `(pid, start_time_ns, run_token)` 精确识别 `pid_reused_or_unowned` 并拒绝误连/误杀（通过）。
- **F4 慢消费者缺失 ACK 背压**：`maxInFlightFrames=2` 严格封顶在途帧数并合并丢弃过时流帧，且显式 `Page.captureScreenshot` 不被阻塞或吞没（通过）。
- **F5 资源预算耗尽准入策略**：按票据水位依次执行 `admitted_full -> admitted_degraded -> queued_or_rejected_budget_full`（通过）。
