# SSG / SSR / SPA RoutePlan、边界阶段与宿主能力合同（KOV-706 / Web S1）

## 1. 基线与纯 Kova 演进声明

- **核心编译器仓库基线**（`kova-pl/kova`）：`ffa00842cd1f8b085ea75c797a48b40ec6a33988`（对齐 `KOV-695` `WebPortableProfile v1`）
- **UI 仓库基线**（`kova-pl/ui`）：`7d99127472380c5ab545f739adc927893cf75616`
- **零新语法、零 C++ 侵入**：通过 `x.ui.web` 纯 Kova 数据结构（`RoutePlan`、`BoundarySpec`、`CacheContract`）与 JSON Schema 表达路由渲染计划，不新增编译器专用 DSL 语法，不修改任何遗留 C/C++ 文件。

## 2. 客户端宿主 vs 服务端执行宿主边界

1. **`client_host`（客户端宿主）**：
   - `web_browser`：支持 `ssg`、`ssr`、`spa` 三种渲染模式，以及 `ssg` 静态壳 + `DeferredIslandBoundary` 动态岛组合。
   - `native_desktop_or_mobile`：**仅允许 `spa`**（违规触发 `KS1_001`）。
2. **`server_exec_host`（服务端执行宿主）**：
   - 仅服务于 `web_browser` 的构建期或请求期 HTML 生成（可选 `none_static_only`、`native_ssr_worker`、`node_fetch_esm_worker`、`wasm_edge_worker`）。选择 `native_ssr_worker` 代表用原生进程高效产出 Web SSR 流，决不将非 Web 客户端改变为 SSR。

## 3. 五阶段边界模型与缓存安全红线

1. `BuildSnapshot`：构建期快照求值；若读取时间或随机数必须显式固定 `fixed_build_epoch_iso` 与 `fixed_random_seed`（否则报 `KS1_004`）。
2. `PreFlushRequestGuard`：HTTP 首字节写出前的鉴权、404、301/302 重定向与响应头提交阶段；此阶段可安全更改 HTTP 状态码。
3. `StreamingShellFlush`：首屏 HTML/关键 CSS 壳流式写出阶段；一旦写出，HTTP 状态码锁定不可逆。
4. `DeferredIslandBoundary`：静态壳内的动态异步边界；在 `PureStaticStorage` 适配器下若读取请求私有状态，必须显式绑定 `dynamic_endpoint` 与 `fallback_template_id`（否则报 `KS1_002` / `KS1_005`）。
5. `BrowserProgressiveResume`：客户端按版本化 `build_id` + `state_schema_hash` 接管交互；公共缓存页面严禁把私有 Cookie/会话拼入主文档响应（`KS1_003`）。
