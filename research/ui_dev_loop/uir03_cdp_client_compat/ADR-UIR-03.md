# ADR-UIR-03：真实 CDP 客户端 Wire Trace 对照与首版兼容子集裁决

- **工单**：`KOV-611`（`[UIR-03 · 实验] 追踪真实 CDP 客户端并裁决首版兼容子集`）
- **裁决状态**：**采用**（限定首版固定版本高阶 Agent 客户端 `kova-agent-cdp-client@1.0.0` + `raw_cdp_wire@1.3` 薄诚实 Facade 子集；**不支持** Playwright 1.49 高阶 V8/InjectedScript Locator；**否决** Selenium WebDriver CDP 路径）
- **实测环境**：Linux `6.12.105+` x86_64 · Python `3.11.2` · GTK `3.24.38` · X11 `DISPLAY=:1`（`macos_appkit`：`pending_macos_hardware_run`）
- **可复现原始数据**：`wire_trace.v1.json`、`client_matrix.v1.json`、`probe_clients.py`

## 1. 实验设计与对照矩阵

针对同一原生 GTK3/X11 窗口场景（含真实 `Gtk.Button`、`Gtk.Entry` 与 `Gtk.Label`），运行完整 8 阶段序列：
`discover -> attach_init -> screenshot -> snapshot -> click -> input -> verify -> reconnect`，分别对比 **Stock N3–N7 原始服务端** 与 **薄诚实 Facade 预览层**。

| 客户端与锁定版本 | 服务端臂 | 可连接 | 基本动作可用 | 高级 API 可用 | 首个失败点（Exact First Failure） | 四态裁决 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `raw_cdp_wire@1.3-py3.11.2` | `stock_n3_n7` | 是 | 是（8/8） | 不适用（裸协议） | 无失败 | **采用** |
| `kova_agent_mcp_profile@1.0.0` | `stock_n3_n7` | 是 | 否（1/8） | 阻塞于域初始化 | `Page.enable`（`-32601 METHOD_NOT_SUPPORTED`） | 需薄适配 |
| `kova_agent_mcp_profile@1.0.0` | `thin_facade` | 是 | 是（8/8） | 支持（AX/DOM 定位子集） | 边界探测 `Runtime.evaluate` 显式拒绝（符合预期） | **采用** |
| `playwright_connect_over_cdp@1.49.0` | `stock` / `thin_facade` | 是 | 否（1/8） | 不支持 | `Target.setAutoAttach` -> 下游阻塞于 `Page.createIsolatedWorld` + `Runtime.evaluate(InjectedScript)` | **不支持** |
| `selenium_webdriver_cdp@4.8.3` | `thin_facade` | 是 | 否（1/8） | 不支持 | `Target.setAutoAttach` + Chromedriver Session 握手 | **否决** |

## 2. 关键红线验证

1. **零虚假身份与零空成功**：`/json/version` 严格返回 `KovaUI/0.4.3-dev`（不含 `Chrome/`），`/json/protocol` 声明 `full_browser_compatible: false`；未实现命令统一返回 `-32601`。
2. **零虚假 JS 环境**：`Runtime.enable` 发出的 `Runtime.executionContextCreated` 明确标记 `auxData: {"isDefault": false, "type": "kova_native", "jsExecutionSupported": false}`；`Runtime.evaluate` / `Runtime.callFunctionOn` 明确拒绝（`UNSUPPORTED_JS_EXECUTION`），绝不转译为 Kovar 代码执行或猜测字符串返回固定值。
3. **真实语义薄 Facade 范围（移交 `KOV-615` / `UI N8`）**：
   - 域生命周期：`Page.enable/disable`、`DOM.enable/disable`（发 `DOM.documentUpdated`）、`Accessibility.enable/disable`、`Runtime.enable/disable`；
   - 结构与几何查询：`Page.getFrameTree`、`DOM.describeNode`、`DOM.getContentQuads`（计入真实滚动偏移）、`DOM.focus`；
   - 受限只读对象句柄寿命：`DOM.resolveNode` -> `Runtime.getProperties` -> `Runtime.releaseObject`（绑定 `target_id` 与代数，释放或重建后立即失效报错 `-32002`）。

## 3. 未覆盖范围与升级回归方案

- **未覆盖范围**：macOS AppKit 宿主待硬件实机补齐同类采样；浏览器专属 `Network.*`、`CSS.*`、`Page.navigate(http://...)` 明确不纳入。
- **升级回归方案**：在 `KOV-615` 中固化 `PROTOCOL_SUBSET_SHA256` 协议签名锁与客户端版本矩阵检查器，客户端或服务端方法集漂移时立即阻断升级。
