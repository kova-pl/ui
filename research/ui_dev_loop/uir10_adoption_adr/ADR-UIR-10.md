# ADR-UIR-10：冻结首版平台、CDP 子集、刷新恢复与多 Worktree 隔离采用决策

- **工单**：`KOV-623`（`[UIR-10 · 决策] 冻结首版平台、CDP、刷新与隔离采用 ADR`）
- **总体裁决**：**采用**（冻结保守可验证的首版混合架构与回退基线；对缺席或未实机项明确给出 `证据不足` / `不支持` / `否决` 边界，不自动修改任何 `Backlog` 工单排期）
- **结构化交付物**：`support_fallback_matrix.v1.json`、`downstream_handoff_gates.v1.json`、`verify_uir10_adr.py`

## 1. 七维证据收敛与首版默认/回退表

| 决策维度 | 首版正式采用方案 | 确定性回退路径 | 实测依据与反例保护 | 四态裁决 |
| :--- | :--- | :--- | :--- | :--- |
| 首版原生平台与前台隔离 | Linux GTK `3.24.38` / X11 非抢焦点窗口（`accept_focus=false`），明确声明 `window_server_required` | 显示服务断连时走干净进程重启或显式报错（绝不切换自绘近似图冒充原生成功） | `UIR-01` / `UIR-08`：`N=1/2/4` 并发下 `pointer_drift_px=0`、剪贴板与前台输入 `100%` 完好；`macos_appkit` 标为**证据不足**（待 `KOV-605/606` 实机补测） | **采用**（Linux 基线） |
| 客户端与 CDP 兼容子集 | 固定版本 `kova-agent-cdp-client@1.0.0`（含 `UI N8` 诚实只读句柄 Facade）+ `raw_cdp_wire@1.3` | 退回裸 CDP 显式 `Target.attachToTarget` | `UIR-03`：高阶客户端 `8/8` 阶段全通；明确 `full_browser_compatible: false`、`js_execution_supported: false` | **采用** |
| 观察一致性与增量捕获 | `FrameObservationBarrier`（`latest` / `exact_build`）+ 标准 CDP PNG 与 `RFC-0023` `mmap` 微瓦片零拷贝增量双通道 | 标准 `Page.captureScreenshot` 全窗原生读回 | `KOV-614/617`：`exact_build` 杜绝用 C 图冒充 B；内环微瓦片增量 `p50=0.1332 ms`（`277.6x`），标准 PNG `27.6–37.0 ms` | **采用** |
| 端到端时延承诺口径 | 严格区分「局部编译 / 微瓦片内环耗时」与「Agent 全任务耗时」 | 任何热更新异常退回 `clean_restart` | `UIR-09`：含失败重试与终态冷启动签收的 12 任务配对总耗时中位数 `-19.21%`、Token `-58.16%`、工具调用 `28.5 -> 14.5`；**严禁把 1ms 编译写成 1ms 端到端 UI 承诺** | **采用** |
| 场景恢复与受限重放 | 内环 `StateSchema` 保留/检查点 + 验收门禁与 Schema 变更走 `Fixture` 干净启动 `BoundedReplayRunner` | `Page.reload` 重置 Fixture 种子态或回退上一有效构建（LKG） | `UIR-07`：受限重放 `100%` 抓出热现场漏检的 `init()` 冷启动缺陷（`S5` / `T09`），零重复非幂等副作用，零相似按钮猜测 | **采用** |
| 动态函数替换（`UIR-05`） | **首版默认不启用**，仅使用页面/状态级保守刷新与干净重启 | 保守新进程 `clean_restart` | `KOV-630`（`UIR-05`）结论缺席，按规则明确裁决为**证据不足（首版不采用）**，不阻塞 `F5` / `W6` 交付 | **证据不足（不启用）** |
| 多 Worktree 并发与预算 | 每 `run` 独立命名空间 + Bind-First 端点 + `(pid, start_time_ns, run_token)` 校验 + 对接 `KOV-355` `C-lock` 票据（建议默认 `2` 全速、最多 `4` 降频） | 超预算显式排队或拒绝 | `UIR-08`：5 类争用/故障注入全通，零跨实例串扰，不宣称对任意原生堆内存做硬限制 | **采用** |

## 2. 明确否决与不支持清单（及复评触发条件）

1. **Playwright 1.49 高阶 Locator（`不支持`）**：强依赖 V8 Utility World 注入脚本，违反零虚假 JS 环境红线；仅当未来提供纯 AX/CDP 无脚本官方驱动时复评。
2. **Selenium WebDriver CDP（`否决`）**：会话握手与浏览器强耦合，维护成本高于固定版本 `PinnedAgentCdpClient@1.0.0`。
3. **`Runtime.evaluate` 执行任意 JS 或转译执行 Kovar（`不支持`）**：永久禁止。
4. **原生 IME 预编辑串与按住拖拽跨重载保留（`不支持`）**：统一归入 `reset` 显式释放归零。
5. **非幂等或结果未知外部副作用自动重放（`否决`）**：永久禁止，必须停在中断步等待显式决策。
6. **无图形服务（Zero Display Server）冒充真实原生渲染（`不支持`）**：GTK3/X11 与 AppKit 均诚实声明 `window_server_required`。

## 3. 下游工单实施门禁（`UI F5` / `UI W2` / `UI W6`）

- **`UI F5`（`KOV-624`）**：仅落地已验证的编辑类别→刷新层级路由与稳定 `(template_id, instance_id)` 匹配；在 `KOV-630`（`UIR-05`）给出肯定裁决前严禁默认开启同 ABI 函数补丁。
- **`UI W2`（`KOV-625`）**：消费 `KOV-355` `C-lock` 预算票据约束在途帧/编码并发并执行权属校验清理，不暂停应用业务时钟。
- **`UI W6`（`KOV-629`）**：以双 worktree + 人类前台持续输入 + 8 类边缘/故障场景 + 最终干净冷启动复验签收已实测的 Linux GTK3/X11 + `kova-agent-cdp-client@1.0.0` 组合，不以单次最快样本或裸 FPS 签收。
