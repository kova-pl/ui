# Kova UI 跨端同构与生产级 Remote Control 架构设计

**Astra · 架构审计与工程实施方案**

## 一、审计结论

我的核心建议是：

**将 Kova UI 从“跨平台 UI 框架 + Service SDK”升级为“单一业务运行时 + 多端交互运行时 + 双模式远程访问”的应用框架。**

整个升级围绕四条原则展开。

1. **业务逻辑只有一份**。Native Direct、HTTP、WebSocket、MCP 共用相同的业务 Handler 和权限检查。
2. **业务状态与交互状态分离**。数据库、任务、终端进程由服务端持有，选择、滚动、输入、布局由客户端持有。
3. **语义级 B/S 是主路径**。浏览器运行自己的 Kova Wasm UI，网络只传业务意图和状态变化。
4. **KRT1 矢量投屏是补充路径**。服务于远程协助、原生专属组件和真实桌面接管。

最大的工程风险是过早投入 WebSocket 和远程绘制，而忽略当前已经存在的业务状态所有权、类型契约和包分层问题。

尤其是第一个消费者 `kova-dbx`，它已经能够验证 Service SDK 的基础设计，但还没有形成真正的同构应用。

---

## 二、审计基线与现状

### 2.1 本次审计范围

| 项目 | 本次实际读取版本 |
|---|---|
| `D:\oss\kova-ui` | `2677e03276abd3056a341e383518bde62ae1d0e2` |
| `D:\oss\kova-dbx` | `e01c3be91ec7de4ed785f75479e7c243a1997e48` |
| 包清单声明版本 | Kova `0.5.0` |
| AGENTS.md 锁定工具链 | `0.5.1-dev-u18` |
| Service Generator | `kova-service-gen/0.5.1-v1` |

需要特别说明，DBX 当前工作区存在未提交修改，整个 `x/dbx/service/` 目录处于未跟踪状态。因此本报告以磁盘上的实际源码为准。

为方便后续复核，记录三个关键文件的 SHA-256 前缀。

| DBX 文件 | SHA-256 前缀 |
|---|---|
| `contract.kova` | `038DB7BFBD21AA62` |
| `bs_server.kova` | `A5B05C02AEACD1A7` |
| `bs_client.kova` | `8B2D7F567BF04CFA` |

本次为只读静态审计，没有修改代码、运行构建、启动服务或采集运行帧。下文所有性能数字都是**建议验收目标**，尚无本次运行产物摘要、帧 ID 或实测性能数据。

### 2.2 框架能力成熟度

| 模块 | 已有能力 | 生产化缺口 |
|---|---|---|
| Service IR | 类型、方法、版本、预算、兼容性校验 | 流、视口、能力声明 |
| Native Direct | 生成器已支持类型化直调 | DBX 真实消费者仍走 JSON |
| HTTP | Envelope、版本、认证、错误分类 | 多会话、持久连接、双向流 |
| Scope | 生命周期、代际检查、取消、回收 | 缺少设备与会话身份模型 |
| Plugin | 权限交集、生命周期、声明式投影 | 统一远程身份、持久会话和授权入口 |
| DataGrid | 虚拟视口、缓存预算、代际隔离 | 网络分页、SWR、列式传输 |
| Web Wasm | 自绘架构、IME、WebGPU、Canvas2D | 生产业务接入、离线壳、远程服务桥 |
| Hybrid | Surface、Island、Damage、FrameReceipt | 浏览器原生表单桥接 |
| KRT1 | 编码、解码、Painter 转换、KAI1 | 资源同步、差分、字体一致性、远程输入租约 |
| Telemetry | RPC 计数、帧回执、损伤面积 | 端到端因果链和弱网门禁 |

---

# 三、必须优先解决的六个源码级问题

## P0-1：DBX 当前 Direct 路径仍然执行 JSON

证据：

- [contract.kova:388](D:/oss/kova-dbx/x/dbx/service/contract.kova#L388)
- [bs_client.kova:17](D:/oss/kova-dbx/x/dbx/service/bs_client.kova#L17)
- [codegen.kova:496](D:/oss/kova-ui/x/app/service/codegen.kova#L496)

DBX 当前入口为：

```kova
pub fn dbx_service_dispatch_direct(
    mut ws: DbWorkspace,
    plugins: PluginRegistry,
    method: String,
    payload_json: String,
    ctx: CallContext,
    trace: InvocationTrace,
) -> InvocationResult[String]
```

内部仍然执行：

- 方法字符串分派；
- `json_get_str()`；
- `encode_query_payload()`；
- `encode_connections_payload()`；
- `Buf` 拼装 JSON。

而现有 [test_dbx_v2_bs.kova:136](D:/oss/kova-dbx/tests/test_dbx_v2_bs.kova#L136) 检查的是：

```text
direct_calls = 5
http_calls = 0
wire_codec_calls = 0
```

这个测试可以证明没有进入当前计数器记录的 HTTP 和 Wire Codec 路径，但无法证明 JSON 序列化字节数为零。

好消息是，框架 [codegen.kova:510](D:/oss/kova-ui/x/app/service/codegen.kova#L510) 已经存在生成 Typed Direct Client 的逻辑。

**应优先让 DBX 使用现有生成器，再完善生成器能力。**

---

## P0-2：DBX 桌面和 B/S 尚未共享同一业务实例

[bs_server.kova:375](D:/oss/kova-dbx/x/dbx/service/bs_server.kova#L375) 中：

```kova
let mut ws = DbWorkspace.demo_workbench()
let mut plugins = PluginRegistry.with_builtins()
```

这意味着独立启动 `serve` 时会重新创建工作区。

与此同时，[workspace.kova:140](D:/oss/kova-dbx/x/dbx/model/workspace.kova#L140) 中的 `DbWorkspace` 同时持有：

```text
profiles
local
catalog
tabs
active_tab_idx
result
staging
history
redis_entries
ai_messages
is_dark
...
```

其中既有业务资源，也有 UI 私有状态。

如果直接将整个 `DbWorkspace` 暴露给多个浏览器，会产生明显的状态所有权冲突。

**必须先拆 Workspace，再做远控。**

---

## P0-3：生产运行时代码目前归属于 ui-dev

实际包清单：

- [packages/app-sdk/mod.kova](D:/oss/kova-ui/packages/app-sdk/mod.kova)
- [packages/ui-dev/mod.kova:29](D:/oss/kova-ui/packages/ui-dev/mod.kova#L29)

当前 `app-sdk` 主要收录：

```text
controller
handoff
scope
supervisor
task_owner
```

而 `x/app/service/*`、`x/app/plugin/*` 均列在 `ui-dev`。

这会让生产应用复用服务能力时面临引入开发工具层的依赖问题。

建议重新划分包归属：

| 模块 | 目标归属 |
|---|---|
| `runtime.kova`、`session.kova`、`stream.kova` | `app-sdk` |
| `binary_frame.kova`、`viewport.kova`、`policy.kova` | `app-sdk` |
| 插件类型、权限、生命周期、运行时 Registry | `app-sdk` |
| HTTP、WebSocket、SSE、远程网关 | 新增 `app-transport` |
| IR 解析、兼容性、生成器、MCP Schema 导出 | `ui-dev` |
| DataGrid、Hybrid、KRT1、TelemetryBadge | `ui-core` / `ui-kit` |

同时拆开当前 [service.kova](D:/oss/kova-ui/x/app/service/service.kova) 的聚合依赖，避免运行时入口传递性引入生成器和 HTTP。

---

## P0-4：IR 与实际业务契约存在偏差

[contract.kova:140](D:/oss/kova-dbx/x/dbx/service/contract.kova#L140) 当前定义了八个方法：

```text
connections
query
schema
diff
ddl
transfer
ai_assist
plugins
```

所有响应均为 `JsonResp`。

其中：

- `SqlReq` 声明了 `sql`，实际 Handler 还读取 `connection_id`。
- `DdlReq` 和 `TransferReq` 声明了 `table`，实现还读取 `dialect`。
- `query` 的执行路径调用 `ws.local.execute(sql)`。
- `encode_query_payload()` 最多返回 25 行。
- `schema` 当前直接读取 `ws.catalog`。

意味着当前 IR 尚不足以完整描述真实业务行为。

**M1 必须把 IR 升级成真实业务契约的唯一来源。**

---

## P0-5：现有 B/S Server 是本地验证入口

[bs_server.kova:270](D:/oss/kova-dbx/x/dbx/service/bs_server.kova#L270) 使用同步的：

```text
accept
  → read_http_req
  → dispatch
  → send
  → close
```

这适合 Loopback 验证，但不能直接承担持续订阅、多端并发和长时间查询。

现有服务、插件投影和 MCP 也采用各自的上下文处理路径，需要收敛到同一个经过认证的远程入口。

应保留当前 Loopback 测试模式，单独增加生产级 Gateway，并默认关闭远程接入。

---

## P0-6：Web 自绘基础已经具备，DBX 尚未完成真实 Wasm 启动

[bs_server.kova:115](D:/oss/kova-dbx/x/dbx/service/bs_server.kova#L115) 的 Manifest 明确标记：

```text
runtime_mjs_present_wasm32_not_prebuilt_locally
```

当前 HTML Shell 提供 SQL 表单、按钮、JSON 展示和 Canvas 容器。

因此，当前 DBX B/S 已经可以作为服务契约验证入口，尚不能认定为桌面工作台的 Wasm 同构版本。

这也是为什么 M1、M2 应当明确区分：

- Service 同构；
- UI 同构；
- 真实 Wasm 产物；
- 真实业务操作验收。

---

# 四、目标总体架构

```mermaid
flowchart TB
    subgraph Clients["客户端交互运行时"]
        N["Native Desktop<br/>Kova UI"]
        W["Browser / PWA<br/>Kova Wasm UI"]
        M["Mobile<br/>Wasm / Native"]
        R["Remote Viewer<br/>KRT1 Replay"]
    end

    subgraph Adapters["传输与调用适配"]
        D["Typed Direct Client"]
        H["HTTP JSON / Binary"]
        S["WebSocket / SSE"]
        T["KRT Remote Transport"]
    end

    subgraph Server["单一应用业务运行时"]
        G["Session / Policy / Gateway"]
        C["Generated Typed Service"]
        E["Application Engine"]
        B["Topic Journal / Snapshot"]
        V["Viewport / Cursor Store"]
        P["Plugin Runtime"]
    end

    subgraph Resources["权威资源"]
        DB["Database"]
        TASK["Task Store"]
        PTY["Terminal Process"]
        F["File / Object Store"]
    end

    N --> D
    W --> H
    W --> S
    M --> H
    M --> S
    R <--> T

    D --> G
    H --> G
    S --> G
    T --> G

    G --> C
    C --> E
    E --> B
    E --> V
    E --> P

    E --> DB
    E --> TASK
    E --> PTY
    E --> F
```

## 4.1 三种部署模式

| 模式 | 部署结构 | 适用场景 |
|---|---|---|
| Embedded | Desktop UI + Engine 同进程 | 默认桌面应用 |
| Headless | Engine 独立运行，Native/Web 接入 | 长期在线、多人访问 |
| Desktop Remote | Desktop 持有 Engine，按需开启 Gateway | 远程办公、临时接管 |

Embedded 模式不能以启动 HTTP 服务作为本地调用的必要条件。

```text
Desktop UI
    → Typed Direct
    → Engine
```

用户开启远控后：

```text
Desktop UI ── Direct ─┐
                      ├── 同一个 Engine
Browser ─── WS/HTTP ──┘
```

如果 Engine 已经独立部署，则桌面客户端可以使用相同的 Remote Client。

**0 JSON 是同进程 Direct 的保证。跨进程调用需要独立声明 IPC 编码成本。**

## 4.2 状态所有权

建议明确分成四种状态。

| 状态 | 所有者 | 是否跨端同步 |
|---|---|---|
| Authoritative State | Engine | 是 |
| Session Projection | Session | 仅该会话 |
| View State | Native/Wasm UI | 默认否 |
| Ephemeral Input | 当前交互端 | 默认否 |

不要将整个 UI Store 做跨网络复制。

网络协议只暴露：

```text
Command
Query
Subscription
Snapshot
Viewport
Resource
```

---

# 五、实时双向增量流

目标文件：

```text
x/app/service/stream.kova
x/app/service/journal.kova
x/app/service/snapshot.kova
x/app/service/optimistic.kova
```

以上均为建议新增文件。

## 5.1 明确同构边界

本地 Channel、WebSocket、SSE 应共享同一套状态机。

```text
                  Service Event
                        │
                 Topic Journal
                        │
               Subscription Engine
             ┌──────────┼──────────┐
             │          │          │
          Channel    WebSocket    SSE
             │          │          │
             └──────────┼──────────┘
                        │
                  Client Reducer
```

Channel 和 WebSocket 的物理行为不同，业务层可以拥有一致的订阅、取消、确认、恢复和错误语义。

| 能力 | Direct | WebSocket | SSE |
|---|---|---|---|
| 订阅 | Channel | Subscribe | GET Stream |
| 下行增量 | Typed Event | Binary / JSON | Event Stream |
| 上行命令 | Typed Handler | Command | HTTP POST |
| ACK | 本地确认 | ACK Frame | HTTP POST |
| 大数据 | Typed Buffer | Binary Frame | 独立 HTTP Binary |
| 恢复 | Cursor | Cursor | Last-Event-ID + Cursor |

SSE 单向传输，应明确采用 POST 作为上行补充。

## 5.2 核心类型草案

以下类型和签名均为拟新增设计，沿用仓库现有 `Vec`、`Channel`、`Result`、`@unique` 和 `@io` 风格，未经过编译验证。

```kova
package x.app.service.stream

import std.collections.{Vec}
import std.sync.{Channel}
import x.app.service.runtime.{ServiceError}

pub enum PatchKind {
    Replace,
    Upsert,
    Remove,
    Append,
    Invalidate,
}

pub enum DeliveryClass {
    Reliable,
    Coalescible,
    Ephemeral,
}

pub struct StreamCursor {
    pub epoch: u64,
    pub seq: u64,
}

pub struct SubscribeRequest {
    pub topic: String,
    pub cursor: StreamCursor,
    pub schema_revision: u64,
    pub credit_bytes: i64,
}

pub struct StatePatch[T] {
    pub topic_id: u64,
    pub epoch: u64,
    pub seq: u64,
    pub base_revision: u64,
    pub revision: u64,
    pub operation_id: String,
    pub kind: PatchKind,
    pub value: T,
}

pub struct StreamAck {
    pub subscription_id: u64,
    pub applied_seq: u64,
    pub credit_bytes: i64,
}

pub enum ResumeDecision {
    Replay,
    Snapshot,
    Reject,
}
```

Direct 侧目标：

```kova
Channel[StatePatch[TaskDelta]]
Channel[StatePatch[QueryProgress]]
Channel[StatePatch[TerminalChunk]]
```

`TaskDelta`、`QueryProgress` 等由消费者定义或生成。

不建议将 `StatePatch` 统一做成 `payload_json: String`，否则 Direct 会重新退化成字符串协议。

对于大型数据载荷，Patch 只传递类型化描述信息和受控数据引用，由数据通道负责交付。

## 5.3 必须区分五种版本号

这是整个增量同步设计的关键。

| 字段 | 含义 |
|---|---|
| `epoch` | 当前权威数据流世代 |
| `seq` | 当前订阅流的顺序号 |
| `revision` | 业务实体版本 |
| `scope_generation` | 本地 Scope 生命周期代际 |
| `policy_revision` | 权限策略版本 |

例如：

- 服务重建且无法恢复原日志时，改变 `epoch`。
- 同一个任务连续修改两次，增加 `revision`。
- 发生重连，保留可恢复的 `epoch`，从 `seq` 继续。
- 组件卸载重建，改变 `scope_generation`。
- 管理员回收权限，改变 `policy_revision` 并停止旧授权流。

不要让这五个字段承担彼此的职责。

## 5.4 Subscribe 与重连续传

建议 WebSocket 控制协议：

```json
{
  "type": "subscribe",
  "topic": "dbx.query.progress",
  "subscription_id": "sub-17",
  "epoch": "28",
  "last_seq": "18290",
  "credit_bytes": 262144
}
```

64 位标识符和序号在 JSON 中采用十进制字符串，避免浏览器 Number 精度丢失。

服务端维护：

```text
TopicJournal
    epoch
    first_seq
    last_seq
    max_entries
    max_bytes
    retention_ms
```

恢复判定：

```text
epoch 不匹配
    → Snapshot

last_seq > last_seq_on_server
    → Reject / Snapshot

last_seq < first_seq - 1
    → Snapshot

其余
    → Replay(last_seq + 1 ... head)
```

订阅流应该绑定：

```text
principal
session_id
topic
filter
authorization_projection
schema_version
```

不能把不同权限投影下的序列号直接混用，否则客户端会把不可见事件误判为丢包。

### 建议初始窗口

| 参数 | 默认值 |
|---|---:|
| 单 Topic 最大记录 | 8,192 |
| 单 Topic 最大字节 | 8 MiB |
| 最大保留时间 | 120 秒 |
| 单订阅待发送预算 | 512 KiB |
| 单会话待发送总预算 | 4 MiB |
| 全局 Journal 预算 | 128 MiB，可配置 |

记录数、字节数和时间任一达到阈值即可淘汰。

共享 Topic 的 Journal 存一份，订阅者只持有 Cursor 和发送状态。

## 5.5 Snapshot Resync

必须解决“快照生成过程中又发生修改”的一致性问题。

```mermaid
sequenceDiagram
    participant C as Client
    participant S as Subscription
    participant E as Engine
    participant J as Journal

    C->>S: Subscribe(epoch=7,last_seq=100)
    S->>J: Check replay window
    J-->>S: first_seq=500
    S->>E: Capture snapshot at H=900
    E-->>S: Snapshot handle + H
    E->>J: Append 901..920
    S-->>C: SnapshotBegin(H=900)
    S-->>C: SnapshotChunk(s)
    S-->>C: SnapshotEnd(digest)
    C->>C: Atomic state replacement
    C->>S: ACK 900
    S-->>C: Replay 901..920
    C->>S: ACK 920
```

关键约束：

1. 获取快照句柄时同时确定高水位 `H`。
2. 后续写入仍然进入 Journal。
3. 客户端在临时状态中接收快照。
4. 校验完成后一次性替换可见状态。
5. 从 `H + 1` 重放。
6. 快照期间若 Journal 再次溢出，放弃该次快照并重新建立一致基线。

百万行查询不应该进行百万行全量快照。

它的 Snapshot 内容应为：

```text
QueryHandle
Schema
SortSpec
FilterRevision
TotalRows
ViewportMetadata
CurrentViewport
```

其他行继续按窗口获取。

## 5.6 背压与 Slow Consumer

建议建立按数据语义区分的拥塞策略。

| 数据类型 | 允许合并 | 允许丢弃 | 超限处理 |
|---|---|---|---|
| 查询进度 | 是 | 中间值 | 保留最新值 |
| 鼠标移动 | 是 | 是 | 最新坐标覆盖 |
| 光标位置 | 是 | 是 | 最新位置覆盖 |
| 表格失效通知 | 是 | 可合并范围 | 范围合并 |
| 任务状态变更 | 有条件 | 否 | 重放或快照 |
| 终端输出 | 否 | 否 | 背压、历史回补 |
| 文件分片 | 否 | 否 | 暂停发送、续传 |
| 审批结果 | 否 | 否 | 持久化并确认 |

合并后的事件应携带覆盖范围：

```text
from_seq = 101
through_seq = 120
revision = 48
```

使客户端能够合法推进到 `120`，避免出现虚假的序号缺口。

建议按队列水位执行：

```text
< 50%     正常发送
50–75%    停止低优先级预取
75–90%    合并允许覆盖的事件
> 90%     暂停生产或进入 Resync
持续超限   关闭慢消费者订阅
```

可靠数据不能静默丢失。

## 5.7 心跳与空闲 CPU

建议：

| 参数 | 初始值 |
|---|---:|
| 活跃连接无数据心跳 | 20 秒 |
| 超时判断 | 60 秒 |
| 首次重连 | 250 ms |
| 最大退避 | 30 秒 |
| 抖动 | 随机化 |
| 无订阅连接 | 到期释放 |

实现原则：

- Direct 使用 Channel 阻塞等待和宿主唤醒。
- Native 复用 [window_shell.kova:233](D:/oss/kova-ui/x/ui/window_shell.kova#L233) 的 `wait_events()` 和 `wake()`。
- Web 采用事件触发渲染。
- 没有失效、动画或输入时不持续运行 RAF。
- 服务端通过阻塞 I/O 或事件调度器等待，禁止每个 Session 启动固定频率轮询。

严格的“0% 空闲 CPU”应拆成两个验收条件：

- 完全离线空闲时没有应用主动轮询及周期性重绘。
- 保持远程连接时允许必要的协议心跳和操作系统唤醒，验收进程 CPU 接近测量噪声下限。

---

# 六、Optimistic UI 与 Revision Fence

120ms RTT 下，用户点击后等待服务器返回再刷新界面，很容易出现明显的迟滞。

解决方式是将 UI 反馈与业务确认分离。

## 6.1 三层状态

```text
Confirmed State
        +
Pending Intents
        ↓
Projected UI State
```

例如任务复选框：

```text
已确认状态      completed = false, revision = 18

用户点击        completed = true
本地立即展示    true, pending

远端确认        revision = 19
移除 Pending    true, confirmed
```

目标是让交互反馈进入下一次本地渲染。

## 6.2 命令契约

```kova
pub struct MutationFence {
    pub epoch: u64,
    pub expected_revision: u64,
    pub operation_id: String,
    pub idempotency_key: String,
}

pub enum MutationStatus {
    Pending,
    Confirmed,
    Rejected,
    Conflict,
    UnknownOutcome,
}

pub struct MutationReceipt {
    pub operation_id: String,
    pub status: MutationStatus,
    pub revision: u64,
    pub applied_seq: u64,
}
```

服务端执行顺序：

```text
Authenticate
    → Authorize
    → Check Idempotency Record
    → Check Epoch
    → Check Entity Revision
    → Execute
    → Commit
    → Publish
    → Return Receipt
```

复用 [runtime.kova](D:/oss/kova-ui/x/app/service/runtime.kova) 已有能力：

- `CallContext.idempotency_key`
- `CallContext.request_id`
- `ServiceError.conflict()`
- `ServiceError.unknown_outcome()`
- `ServiceError.resource_expired()`

## 6.3 冲突回滚

假设存在三个待确认操作：

```text
Base revision 19
    + A 修改标题
    + B 修改优先级
    + C 添加标签
```

如果 B 冲突，不能直接恢复到提交 B 之前保存的整个对象。

正确做法：

```text
最新权威状态
    + 尚未确认且仍然合法的 A
    + 尚未确认且仍然合法的 C
```

重新投影 UI。

同时要求：

- 服务端事件先于 RPC 返回时，通过 `operation_id` 去重。
- RPC 返回先于事件时，保存已确认的 Revision。
- 当结果未知时，通过 Operation Status 查询最终结果。
- 不自动重放无法保证幂等的数据库写入。

### 操作分类

| 操作 | 乐观策略 |
|---|---|
| 展开目录、切换 Tab | 完全本地 |
| 修改任务标题 | 乐观投影 |
| 更新普通表格单元格 | 可乐观，带 Revision |
| SQL 查询 | 立即展示执行中 |
| SQL UPDATE / DELETE | 仅展示待确认 |
| DDL 执行 | 服务端确认 |
| 终端按键 | 有序发送，避免重复回显 |
| 审批、授权、设备吊销 | 权威确认 |

---

# 七、Native Direct 与 B/S 双轨编码

## 7.1 目标调用链

```text
Native Direct

Typed Request
    → Generated Direct Client
    → Typed Handler
    → Typed Response
```

```text
Browser

Typed Request
    → Generated Remote Client
    → JSON / Binary
    → Remote Gateway
    → Typed Handler
    → JSON / Binary
    → Typed Response
```

业务 Handler 不允许依赖 JSON 格式。

### DBX 建议目标接口

```kova
pub struct QueryRequest {
    pub connection_id: String,
    pub sql: String,
    pub max_rows: i64,
}

pub struct QueryOpened {
    pub query_id: String,
    pub snapshot_revision: i64,
    pub total_rows: i64,
    pub total_known: bool,
    pub schema_id: String,
}

pub struct QueryWindowRequest {
    pub query_id: String,
    pub snapshot_revision: i64,
    pub offset: i64,
    pub limit: i64,
    pub prefetch_margin: i64,
}
```

Handler 草案：

```kova
@io
pub fn open_query(
    mut engine: DbxEngine,
    ctx: CallContext,
    move req: QueryRequest,
) -> Result[QueryOpened, ServiceError]
```

```kova
@io
pub fn read_query_window(
    mut engine: DbxEngine,
    ctx: CallContext,
    move req: QueryWindowRequest,
) -> Result[ColumnBatch, ServiceError]
```

这里的 `DbxEngine`、`ColumnBatch` 均为拟新增类型。

当前生成器的 Handler 表使用：

```kova
fn(CallContext, Req) -> Result[Resp, ServiceError]
```

要支持真实的有状态业务，需要扩充生成器，使服务实例显式接收 Engine 所有者或受控的执行端口。

推荐生成基于业务状态类型的 Handler 表，避免全局可变单例。

---

## 7.2 0 字节 JSON 的真实验收

扩展 [InvocationTrace](D:/oss/kova-ui/x/app/service/runtime.kova#L183)。

新增指标：

```text
json_encode_calls
json_decode_calls
json_encoded_bytes
json_decoded_bytes
binary_encode_calls
binary_decode_calls
wire_tx_bytes
wire_rx_bytes
copied_bytes
```

Direct 验收：

```text
direct_calls          > 0
http_calls            = 0
ipc_calls             = 0
wire_codec_calls      = 0
json_encode_calls     = 0
json_decode_calls     = 0
json_encoded_bytes    = 0
json_decoded_bytes    = 0
binary_encode_calls   = 0
```

同时增加构建期依赖检查：

```text
Typed Handler
    禁止调用 transport JSON codec

Direct Client
    禁止调用 HTTP、IPC、binary_frame 编码器

Generated DTO
    与生成的 JSON Adapter 分离
```

避免只依赖人工调用计数器。

业务自身需要操作 JSON 数据库字段时，应作为业务数据处理单独统计，不计入 RPC 协议编码成本。

---

## 7.3 Binary Frame 设计

新增：

```text
x/app/service/binary_frame.kova
x/app/service/column_batch.kova
```

建议新的帧格式命名为 **KBF1**，该名称及格式均为本方案提议。

### 固定头部

统一使用 Little Endian。

| Offset | 长度 | 字段 |
|---:|---:|---|
| 0 | 4 | Magic `KBF1` |
| 4 | 2 | Version |
| 6 | 2 | Flags |
| 8 | 2 | FrameKind |
| 10 | 2 | Codec |
| 12 | 4 | HeaderBytes |
| 16 | 4 | PayloadBytes |
| 20 | 4 | UncompressedBytes |
| 24 | 8 | StreamId |
| 32 | 8 | RequestId |
| 40 | 8 | Sequence |
| 48 | 8 | Revision |
| 56 | 4 | Checksum |
| 60 | 4 | Reserved |

固定头部为 **64 Bytes**。

对于连续字节流，可在外层增加四字节的完整帧长度。WebSocket 已经具有消息边界，可以直接发送完整 KBF1 消息。

### 帧类型

```kova
pub enum BinaryFrameKind {
    ColumnBatch,
    LogChunk,
    FileChunk,
    SnapshotChunk,
    ResourceChunk,
    RenderTape,
}

pub enum CompressionCodec {
    None,
    Deflate,
    Zstd,
}

pub struct BinaryFrameHeader {
    pub version: u16,
    pub flags: u16,
    pub kind: u16,
    pub codec: u16,
    pub header_bytes: u32,
    pub payload_bytes: u32,
    pub raw_bytes: u32,
    pub stream_id: u64,
    pub request_id: u64,
    pub seq: u64,
    pub revision: u64,
    pub checksum: u32,
}
```

建议接口：

```kova
pub fn decode_frame_header(
    input: []u8,
) -> Result[BinaryFrameHeader, ServiceError]

pub fn validate_frame_budget(
    header: BinaryFrameHeader,
    max_wire_bytes: i64,
    max_raw_bytes: i64,
) -> Result[void, ServiceError]

pub fn encode_frame(
    header: BinaryFrameHeader,
    payload: []u8,
) -> Result[Bytes, ServiceError]
```

解码前检查：

- 长度加法和整数转换；
- 完整的 Header 与 Payload 边界；
- 支持的协议和 Codec；
- 解压后总预算；
- 列描述符范围；
- 最大行列数量。

建议默认单帧不超过 1 MiB，解压后的数据不超过 4 MiB。更大的逻辑批次自动分片。

Checksum 负责传输和实现错误检测，身份认证与链路保密由已建立的安全传输提供。

### 压缩策略

| 数据 | 推荐 |
|---|---|
| 小于 4 KiB | 不压缩 |
| 小型控制 JSON | 默认不额外压缩 |
| 重复度高的日志 | Deflate |
| 大型列式结果 | 按协商能力选择 Deflate / Zstd |
| PNG、JPEG 等已压缩资源 | 不重复压缩 |
| Direct | 不执行传输压缩 |

M2 优先支持 `None`，随后接入可验证的 Deflate 实现。

Zstd 作为协商能力保留。只有在满足纯 Kova、已批准的静态实现或宿主现有能力时启用，不为此引入外置 DLL。

---

## 7.4 列式数据结构

DBX 的 [QueryResult](D:/oss/kova-dbx/x/dbx/driver/types.kova#L206) 已经具有：

```text
cols: Vec[ColumnMeta]
cells: Vec[String]
null_flags: Vec[u8]
is_virtual
virtual_table
```

可以沿着这个方向继续演进。

推荐的 `ColumnBatch`：

```kova
pub enum ColumnEncoding {
    I64,
    F64,
    BoolBitmap,
    Utf8,
    DictionaryUtf8,
    Timestamp,
    DecimalText,
    Binary,
}

pub struct ColumnSlice {
    pub column_id: u32,
    pub encoding: ColumnEncoding,

    pub null_offset: u32,
    pub null_bytes: u32,

    pub offsets_offset: u32,
    pub offsets_bytes: u32,

    pub data_offset: u32,
    pub data_bytes: u32,
}

@unique
pub struct ColumnBatch {
    pub row_start: i64,
    pub row_count: i64,
    pub revision: u64,
    pub columns: Vec[ColumnSlice],
    pub storage: Bytes,
}
```

物理布局：

```text
Column Descriptor Table
Null Bitmap A
Fixed Values A
Null Bitmap B
String Offsets B
UTF-8 Blob B
Dictionary C
Dictionary Index C
```

优点：

- 不需要 `Vec[Vec[String]]`。
- 数值类型没有逐行 JSON 字符串转换。
- NULL 和空字符串完全区分。
- Browser 使用 TypedArray 读取。
- Native 可以直接传递拥有所有权的 `ColumnBatch`。
- UI 只为可见单元格执行必要的格式化。

对于高精度 Decimal，在契约尚未支持定点数字编码前使用 `DecimalText` 保留精度。

---

# 八、百万行 DataGrid 与 ViewportWindow

这一部分不需要重新实现虚拟表格。

现有源码已经提供了两个重要基础：

- [data_grid_v2.kova:706](D:/oss/kova-ui/x/ui/kit/data_grid_v2.kova#L706) 的 `compute_visible_window()`；
- [data_grid_state.kova:105](D:/oss/kova-ui/x/ui/surfaces/data_grid_state.kova#L105) 的 `DataWindowStore`。

后者已经实现：

```text
行数预算
字节预算
未知总行数
snapshot_gen
frame_epoch
取消
RowViewToken
缓存淘汰
```

应在现有表格和服务端之间添加标准视口协议。

## 8.1 ViewportWindow

```kova
pub struct ViewportWindow {
    pub offset: i64,
    pub limit: i64,
    pub prefetch_margin: i64,
}

pub struct ViewportRequest {
    pub resource_id: String,
    pub snapshot_revision: u64,
    pub window: ViewportWindow,
    pub request_generation: u64,
    pub projection_id: String,
}

pub struct ViewportMeta {
    pub offset: i64,
    pub returned_rows: i64,
    pub total_rows: i64,
    pub total_known: bool,
    pub has_more: bool,
    pub snapshot_revision: u64,
}
```

请求示例：

```json
{
  "query_id": "q_101",
  "snapshot_revision": "17",
  "offset": 500000,
  "limit": 80,
  "prefetch_margin": 160
}
```

对应的读取范围：

```text
[499840, 500240)
```

也就是 400 行。

推荐初始配置：

| 项目 | 建议值 |
|---|---:|
| 默认页大小 | 256 行 |
| 可见窗口 | 根据 Grid 实测 |
| 预取 | 前后 1–2 页 |
| 单次最大窗口 | 2,048 行 |
| 并行视口请求 | 2 |
| 单表缓存 | 16–32 MiB |
| 大字段 | 单独延迟读取 |

以上限值还应受总字节预算约束，避免少数超大单元格撑爆页面。

## 8.2 浏览器滚动执行链

```text
Wheel / Touch
    → 本地更新 ScrollOffset
    → compute_visible_window()
    → 查询 DataWindowStore
       ├─ Hit     → 立即绘制
       ├─ Stale   → 绘制旧数据并后台刷新
       └─ Miss    → 占位行 + 请求缺失窗口
```

任何滚轮事件都不应该直接对应一次 RPC。

只在以下情况触发网络：

- 可见窗口离开缓存安全区；
- 预取余量低于阈值；
- 查询条件变化；
- 数据源发出失效通知。

## 8.3 SWR 与现有实现的冲突

[data_grid_state.kova:138](D:/oss/kova-ui/x/ui/surfaces/data_grid_state.kova#L138) 中：

```kova
pub fn begin_snapshot_load(...)
```

会清空缓存行、索引和已有统计。

所以不能在每次后台刷新时直接调用该方法，否则表格将出现闪白。

建议新增：

```kova
pub fn begin_revalidate(
    mut self,
    revision: u64,
) -> u64

pub fn commit_revalidated_page(
    mut self,
    generation: u64,
    move batch: ColumnBatch,
) -> Result[void, DataDenseError]

pub fn discard_revalidation(
    mut self,
    generation: u64,
) -> void
```

具体策略：

```text
Active Snapshot
    保持可绘制

Pending Snapshot
    接收新窗口

关键可见窗口完整
    → 原子切换

过期响应
    → 丢弃并释放
```

如果查询、排序、权限或连接身份不同，不允许用旧结果填充新查询。

缓存键至少包括：

```text
session_id
resource_id
snapshot_revision
projection_id
sort_revision
filter_revision
page_index
```

权限被回收时立即清理对应缓存。

## 8.4 大数据源的真正约束

百万行体验的关键还在服务端。

建议在 DBX 增加统一的 Query Cursor 抽象。

| 数据源 | 窗口实现 |
|---|---|
| Local 虚拟结果 | 复用 `virtual_cell()` / `virtual_is_null()` |
| 已物化结果 | 当前页范围切片 |
| 支持游标的数据库 | 服务端 Cursor |
| 顺序流式结果 | Append + 已读取窗口 |
| 随机跳转需求 | 分页索引、书签或受控临时结果集 |

不能把百万行先全部转成字符串再做前端分页。

同时需要明确区分：

- 可随机访问的数据源；
- 只能向前读取的数据源；
- 总行数未知的数据源；
- 可以准确 COUNT 的数据源。

建议返回能力元数据：

```text
supports_random_access
supports_seek
total_known
supports_cancel
snapshot_consistency
```

避免 UI 为了展示总数而额外发起昂贵的全表 COUNT。

---

# 九、构建期 Codegen 自动化

现有基础：

- [ir.kova](D:/oss/kova-ui/x/app/service/ir.kova)
- [compat.kova](D:/oss/kova-ui/x/app/service/compat.kova)
- [codegen.kova:695](D:/oss/kova-ui/x/app/service/codegen.kova#L695)
- [mcp_export.kova](D:/oss/kova-ui/x/app/service/mcp_export.kova)

现有 `GeneratedBundle` 已经包含：

```kova
pub struct GeneratedBundle {
    pub ir_fingerprint: String,
    pub generator_version: String,
    pub kova_source: String,
    pub schema_json: String,
    pub mcp_json: String,
}
```

应该将当前生成逻辑提升为构建流水线的正式阶段。

## 9.1 消费者目录设计

建议 DBX 新增：

```text
services/
    dbx_workbench.service.json
    dbx_workbench.baseline.json
    dbx_workbench.mcp.allowlist.json

x/dbx/service/
    handlers.kova
    engine.kova
    query_cursor.kova
    session_state.kova

    generated/
        dto.kova
        handlers.kova
        direct_client.kova
        http_client.kova
        http_dispatch.kova
        json_codec.kova
        binary_codec.kova
        stream_bindings.kova
        metadata.kova
```

消费者手写部分主要剩下：

```text
Service IR
Business Handler
Engine
Business Policy
```

## 9.2 构建流水线

新增工具：

```text
x/tooling/service_gen.kova
```

建议新增 CLI，以下命令尚不存在：

```powershell
kova-ui service generate --manifest services/dbx_workbench.service.json
```

```powershell
kova-ui service check --manifest services/dbx_workbench.service.json
```

执行顺序：

```text
Read IR
    → parse_service_ir
    → validate_service_ir
    → check_compatibility
    → compute_ir_fingerprint
    → generate_service_bundle
    → Emit Typed Sources
    → Compile Generated Sources
    → Test Direct / HTTP / Stream Parity
```

生成结果缓存键：

```text
IR fingerprint
Generator version
Compiler ABI
Target package
Binding options
MCP allowlist fingerprint
```

在根 `mod.kova` 保留正式目标定义。先使用明确的生成前置步骤，确认锁定编译器支持的构建扩展能力后再接入自动前置依赖，避免假设存在未经验证的 `preBuild` 语法。

## 9.3 IR 扩充

建议增加：

```json
{
  "method_id": "read_query_window",
  "effect": "read",
  "transport": "binary",
  "required_scope": "dbx.query.read",
  "streaming": false,
  "viewport": true,
  "max_request_bytes": 8192,
  "max_response_bytes": 1048576,
  "idempotency": "optional"
}
```

现有 [ir.kova:1058](D:/oss/kova-ui/x/app/service/ir.kova#L1058) 已限制 `effect` 的合法取值为：

```text
read
write
idempotent_write
```

因此应增加独立的 `streaming` 和 `transport` 属性，保留原有业务副作用语义。

同时扩展 `check_compatibility()` 对以下变化的判断：

- DTO 字段与枚举兼容性；
- Stream Patch Schema；
- Binary Frame Version；
- 必需权限变化；
- Snapshot 格式变化；
- 资源预算收紧；
- 方法幂等语义变化。

值得顺手解决的是 [codegen.kova](D:/oss/kova-ui/x/app/service/codegen.kova) 内多个循环仍采用 `s = s + ...` 构造源码。建议统一替换为仓库已有的 `std.fmt.Buf` 或等价的单次构建器。

---

# 十、多端多会话隔离

## 10.1 Scope 生命周期模型

[x/app/scope.kova](D:/oss/kova-ui/x/app/scope.kova) 已有：

```kova
pub enum ScopeKind {
    Application,
    Connection,
    Session,
    Request,
    Component,
    Operation,
    Transaction
}
```

以及：

```text
AppScopes.open
AppScopes.admit
AppScopes.admit_latest
AppScopes.claim
AppScopes.finish
AppScopes.close
AppScopes.retire
```

建议复用现有实现，不再建立第二套生命周期框架。

### 推荐结构

```text
Application
 ├── Connection A
 │    └── Session A
 │         ├── Request
 │         │    └── Transaction
 │         ├── Operation
 │         │    └── Transaction
 │         └── Component
 │
 ├── Connection B
 │    └── Session B
 │
 └── Resumable Session C
      ├── Request
      └── Operation
```

现有 `ScopeKind.Session` 允许直接挂在 Application 下，这是实现掉线续传的一个重要优势。

建议支持两种 Session：

| 类型 | 生命周期 |
|---|---|
| Connection-bound | 连接断开立即释放 |
| Resumable | Application 持有，断开进入短暂保留 |

可恢复会话不应完全依附于已关闭的物理连接。

重连时验证设备、身份和策略，重新绑定新的 Connection。旧 Connection 的 WorkTicket 不得直接转移。

## 10.2 Session 结构

```kova
pub struct SessionId {
    pub value: String,
}

pub struct DeviceId {
    pub value: String,
}

pub enum SessionPhase {
    Active,
    Detached,
    Revoked,
    Expired,
    Closing,
}

pub struct ServiceSession {
    pub id: SessionId,
    pub device_id: DeviceId,
    pub principal: String,
    pub scope: ScopeId,
    pub epoch: u64,
    pub policy_revision: String,
    pub phase: SessionPhase,
    pub expires_at_ms: i64,
    pub resume_until_ms: i64,
}

pub struct SessionBudget {
    pub max_requests: i64,
    pub max_subscriptions: i64,
    pub max_cursors: i64,
    pub max_pending_bytes: i64,
    pub max_cache_bytes: i64,
}
```

`ScopeId` 仅用于本地生命周期管理，禁止将其直接当作客户端可用的身份凭证。

## 10.3 AppScopes 使用细节

[scope.kova:261](D:/oss/kova-ui/x/app/scope.kova#L261) 的 `claim()` 明确要求目标必须与 WorkTicket 所属 Scope 一致，且只允许发布一次。

因此：

- 每个独立视口使用自己的请求 Scope。
- 每次新查询可使用 `admit_latest()`。
- 不要在整个 Session 上共享一个 latest ticket。
- Stream 不应通过同一个 WorkTicket 重复发布。
- 持续订阅持有自己的 Operation 生命周期，每次异步交付按需要单独申请发布许可。
- 无论完成、取消还是拒绝，都要执行对应的 `finish()`。

否则一个表格刷新可能取消另一个表格的加载。

---

## 10.4 三个应用的状态划分

DBX 部分依据本次读取的真实代码。`kova-task`、`kova-terminal` 未在本次指定仓库内审计，以下为建议采用的领域划分，不声明它们已经具有对应实现。

| 应用 | Application 全局真相 | Session 隔离 | 纯 UI 本地状态 |
|---|---|---|---|
| kova-dbx | 数据库资源、连接配置、Catalog、权限策略 | 当前连接、Query Cursor、事务、查询结果、草稿、审批上下文 | Tab、滚动、选择、编辑框、主题 |
| kova-task | 任务实体、依赖关系、项目、审批记录 | 用户筛选、已授权数据投影、未提交草稿 | 看板布局、拖拽、展开状态 |
| kova-terminal | 受控 PTY、进程、输出历史 | Attach 权限、控制权、输出游标 | 字体、选择、滚动、输入法 |

终端场景尤其需要区分：

```text
TerminalProcessId
TerminalAttachmentId
ControllerLeaseId
```

多个设备可以共享查看权限，但默认只有一个设备拥有输入权。

## 10.5 DBX 具体拆分

建议现有：

```text
DbWorkspace
```

逐步拆成：

```text
DbxEngine
    profiles
    local
    catalog
    plugin runtime
    query registry

DbxSessionState
    active_connection
    query handles
    transaction handles
    staging
    private history
    ai conversation

DbxViewState
    view
    tabs
    active_tab_idx
    selected rows
    scroll
    theme
    layout
```

数据库连接配置可以共享，实际数据库连接、事务和权限上下文必须按业务规则租用和隔离。

不要让多个浏览器直接共用同一条带未提交事务的数据库连接。

---

# 十一、生产级 Remote Control 安全闭环

本节为防御性架构设计，重点是身份建立、授权、隔离、撤销和审计。

## 11.1 远程接入默认关闭

默认状态：

```text
Remote Control: Disabled
Public Listener: Disabled
Anonymous Remote Session: Disabled
Remote File Access: Disabled
Remote Plugin Loading: Disabled
Remote Input: Disabled
```

用户显式开启后，才建立访问入口。

建议生产模式统一经过以下流程：

```text
Transport
    → Origin / Connection Policy
    → Authentication
    → Device Registry
    → Session
    → Authorization
    → Service / Plugin / MCP / KRT
    → Audit
```

当前已有 `HttpAuthPolicy` 和 `extract_call_context()` 可保留作为 HTTP 协议适配基础。

生产身份由服务端通过认证结果生成。客户端提交的 Principal、Policy Revision 和 Client Target 只能作为协议输入，不能直接决定最终授权身份。

---

## 11.2 配对流程

```mermaid
sequenceDiagram
    participant D as Desktop
    participant G as Gateway
    participant B as Browser

    D->>G: 开启远控
    G-->>D: 一次性配对码 / QR
    B->>G: 提交配对凭据和设备信息
    G-->>D: 展示待授权设备
    D->>G: 确认设备和权限
    G-->>B: 建立设备身份与短期会话
    B->>G: 建立授权连接
    G-->>B: Session + Capabilities
```

建议参数：

| 项目 | 建议值 |
|---|---:|
| 数字配对码 | 6 位 |
| 配对有效期 | 90 秒 |
| 单次配对最大尝试 | 5 次 |
| QR 配对凭据 | 高熵、一次性 |
| Access Token | 10 分钟 |
| Refresh Token | 7 天，可配置 |
| 断线 Session 保留 | 120 秒 |
| 高风险操作确认 | 单次、短时有效 |

六位配对码必须配合短有效期、速率限制、一次性消费和桌面人工确认。二维码承载独立的高熵配对凭据。

设计依据可参考 [RFC 8628 Device Authorization Grant](https://www.rfc-editor.org/rfc/rfc8628.html#section-5.1)。

## 11.3 Token 与设备吊销

建议：

- Access Token 为短生命周期的服务端可验证凭据。
- Refresh Token 每次刷新轮换。
- 服务端保留轮换关系和失效状态。
- 发现已消费凭据再次出现时，停止该授权链并要求重新认证。
- 浏览器优先使用同源、安全的 HttpOnly Cookie 管理长期会话凭据。
- Native 通过操作系统安全存储保存设备凭据。
- 不将长期凭据写入 URL、日志、LocalStorage 或离线缓存。

轮换策略参考 [RFC 9700 §4.14.2](https://www.rfc-editor.org/rfc/rfc9700.html#section-4.14.2)。

设备吊销必须触发完整的运行时清理：

```text
Revoke Device
    → Invalidate Refresh Grant
    → Revoke Active Sessions
    → Stop Streams
    → Release Remote Control Lease
    → Cancel Owned Operations
    → Rollback Uncommitted Transactions
    → Release Cursor Resources
    → Close Connections
    → Audit
```

不能只等待 Access Token 自然过期。

WebSocket 应在连接建立及会话存续期间执行身份与权限检查，规范化 Origin 校验、消息预算和关闭行为。可参考 [OWASP WebSocket Security Cheat Sheet](https://cheatsheetseries.owasp.org/cheatsheets/WebSocket_Security_Cheat_Sheet.html)。

---

## 11.4 RBAC 与 Capability

建议四个基础角色。

| 操作 | Viewer | Approver | Operator | Admin |
|---|:---:|:---:|:---:|:---:|
| 查看允许的数据 | ✓ | ✓ | ✓ | ✓ |
| 查看投屏 | 授权后 | 授权后 | 授权后 | ✓ |
| 提交普通写入 | — | — | ✓ | ✓ |
| 审批高风险操作 | — | ✓ | — | 按策略 |
| 终端输入 | — | — | 单独授权 | 单独授权 |
| 数据导出 | — | — | 单独授权 | 单独授权 |
| 远程控制桌面 | — | — | 单独授权 | 单独授权 |
| 管理设备 | — | — | — | ✓ |
| 管理插件白名单 | — | — | — | ✓ |

实际执行时使用 Capability。

```text
dbx.connection.list
dbx.schema.read
dbx.query.read
dbx.query.write
dbx.ddl.execute
dbx.export.create

task.read
task.update
task.approve

terminal.attach
terminal.input

remote.screen.view
remote.input.control
remote.clipboard.read
remote.clipboard.write

device.revoke
plugin.manage
```

角色是权限模板，最终权限取交集：

```text
Principal Scopes
    ∩ Device Grant
    ∩ Session Grant
    ∩ Host Policy
    ∩ Resource Policy
    ∩ Plugin Manifest
```

直接复用：

- [permission.kova:24](D:/oss/kova-ui/x/app/plugin/permission.kova#L24) `intersect_scopes()`；
- `resolve_delegation_scopes()`；
- `project_permissions()`；
- `has_projected_permission()`；
- [mcp_gate.kova](D:/oss/kova-ui/x/app/plugin/mcp_gate.kova) `evaluate_mcp_invocation()`。

高风险动作建议将审批绑定到操作内容、目标资源、操作者、版本和有效期，避免批准后再改变执行内容。

## 11.5 文件与插件沙箱

浏览器应使用不透明资源句柄：

```kova
pub struct FileGrant {
    pub object_id: String,
    pub session_id: String,
    pub allowed_bytes: i64,
    pub expires_at_ms: i64,
    pub writable: bool,
}
```

浏览器提交：

```json
{
  "object_id": "file_726",
  "offset": 65536,
  "length": 65536
}
```

资源由宿主选择、授权和打开。应用层不接受任意宿主文件路径作为远程文件能力。

插件方面已有良好基础：

- [types.kova](D:/oss/kova-ui/x/app/plugin/types.kova) 的 `ClientTarget.WebBrowser`；
- `PluginError.WebNativeLoaderForbidden`；
- [http_projection.kova:82](D:/oss/kova-ui/x/app/plugin/http_projection.kova#L82) 的 `is_native_loader_request()`；
- [view_model.kova](D:/oss/kova-ui/x/app/plugin/view_model.kova) 的 `DeclarativeViewModel`；
- `NativeDeep` 的 Web Fallback 契约。

生产化建议：

1. Browser 永远只接收声明式描述、允许的数据和受控行为。
2. Web 客户端不具备加载 `.dll`、`.so`、`.dylib` 的能力。
3. 插件使用宿主批准的标识、版本和完整性清单。
4. 插件调用与 Service、MCP 共用授权检查。
5. Plugin Registry 按应用生命周期管理，ViewSession 按会话隔离。
6. 原生专属插件没有 Web Fallback 时，明确返回不可用原因，或者由用户主动切换至受授权投屏。

DBX 当前 [contract.kova:660](D:/oss/kova-dbx/x/dbx/service/contract.kova#L660) 的插件投影每次构造 Registry，建议迁移到持久化的 `DbxEngine` 插件运行时。

---

## 11.6 公网穿透与零裸端口暴露

| 方案 | 部署成本 | 用户体验 | 推荐场景 |
|---|---|---|---|
| Tailscale Serve | 低 | 较好 | 第一阶段远程办公 |
| SSH Tunnel | 低 | 依赖技术操作 | 开发、维护、临时访问 |
| E2EE Relay | 高 | 可以做到产品化 | 面向普通终端用户 |

### 首选方案：Tailscale

```text
Browser
    → Tailnet HTTPS
    → Tailscale Serve
    → 127.0.0.1 Gateway
    → Kova Engine
```

保留现有 Loopback 监听思路，通过受控的私有网络提供访问。

Tailscale 官方文档说明了 [Serve 对 Tailnet 内服务的代理机制](https://tailscale.com/kb/1312/serve)。应用本身仍需完成设备配对和操作级授权。

### 第二选择：SSH Tunnel

适合已经拥有受管 SSH 环境的团队。服务保持本地监听，借助已有的受控隧道访问，可参考 [OpenSSH 本地转发说明](https://man.openbsd.org/ssh.1)。

### 产品化方向：E2EE Relay

```text
Desktop ── 出站加密连接 ──┐
                          Relay
Browser ── 出站加密连接 ──┘
```

Relay 的职责限制为连接协调、密文转发、配额管理与必要的运行指标。

端到端加密使用经过审查的标准协议和成熟实现。浏览器应用的加载来源也必须可信，避免把客户端代码交付权交给不可信中继。

**建议 M3 支持 Tailscale 和已有隧道环境，M4 再决定是否建设自有 Relay。**

---

# 十二、浏览器 Wasm 体验补齐

## 12.1 保持 `kova:web_pal` v1 边界

[docs/web-self-drawn.md](D:/oss/kova-ui/docs/web-self-drawn.md) 已明确：

- 结构、布局、状态机、交互和命中测试由 Kova Wasm 管理；
- 浏览器承担 GPU、文本栅格化、图片解码、IME、剪贴板和无障碍桥接。

新增网络能力不应破坏已冻结的 `kova:web_pal` v1 ABI。

建议增加独立、可协商的服务桥接命名空间，例如：

```text
kova:service_pal_v1
```

浏览器端职责：

```text
Fetch
WebSocket
SSE
AbortController
Binary Transfer
Connection Lifecycle
```

Wasm 端职责：

```text
Typed DTO
State Reducer
Optimistic Projection
Viewport Planning
UI Layout
Interaction
```

JS 不维护第二份业务 Store。

---

## 12.2 Desktop 与 Browser-Safe Keymap

现有 [input_bindings.kova:215](D:/oss/kova-ui/x/ui/kit/input_bindings.kova#L215) 的：

```kova
InputBindingRegistry.with_desktop_defaults()
```

绑定了 F5、Ctrl+Tab、Ctrl+F、Ctrl+K、Alt+Left 等快捷键。

这些在浏览器中可能与宿主行为冲突。

新增：

```kova
pub enum KeymapProfile {
    Desktop,
    BrowserSafe,
    Mobile,
}

pub enum ShortcutPolicy {
    HostReserved,
    Application,
    ContextOnly,
    Disabled,
}
```

建议映射：

| 能力 | Desktop | Browser-Safe |
|---|---|---|
| 刷新数据 | F5 | Alt+Shift+R 或按钮 |
| 应用内搜索 | Ctrl+F | 编辑区上下文或按钮 |
| 命令面板 | Ctrl+K | Ctrl+Shift+K 可配置 |
| 下一个 Tab | Ctrl+Tab | 应用内自定义组合 |
| 上一个页面 | Alt+Left | 应用导航按钮 |
| 缩放 | Ctrl+Wheel | 特定画布上下文 |
| 保存 | Ctrl+S | 编辑区明确接管 |

浏览器端还需要根据实际平台和浏览器保留行为调整组合，不假设任何快捷键都一定可捕获。

现有 [kova-ui-input.mjs:279](D:/oss/kova-ui/web/runtime/kova-ui-input.mjs#L279) 已按 `handled === true` 决定是否 `preventDefault()`，可继续复用。

新增规则：

```text
浏览器保留快捷键   → 不拦截
IME composing     → 不执行普通命令
应用上下文未命中   → 不拦截
控件明确处理       → preventDefault
```

用户重新绑定快捷键时也必须经过 Profile 检查。

---

## 12.3 Pop-Out 自动降级

Native 已有：

[window_shell.kova:177](D:/oss/kova-ui/x/ui/window_shell.kova#L177)

```kova
create_owned(...)
```

Web 端建议复用：

[overlay_portal.kova:110](D:/oss/kova-ui/x/ui/runtime/overlay_portal.kova#L110)

```text
OverlayPortalStack
OverlaySpec
push_overlay
dismiss_overlay
hit_test_with_overlays
next_trapped_focus
```

新增：

```kova
pub enum WindowPresentation {
    NativeOwned,
    FloatingPortal,
    Docked,
    MobileSheet,
}

pub enum WindowIntent {
    Detach,
    Attach,
    Focus,
    Close,
}
```

统一入口：

```text
WindowIntent.Detach
    │
    ├─ Native Desktop → create_owned
    ├─ Browser        → FloatingPortal
    └─ Mobile         → MobileSheet
```

Floating Portal 需要提供：

- 拖拽和尺寸调整；
- 前后层次；
- 焦点管理；
- 键盘访问；
- 最小化和恢复；
- 原位置重新停靠；
- 保留原有 Component 与业务状态。

默认不依赖 `window.open()`。

---

## 12.4 PWA Service Worker 离线秒开

现有 [web_drawn_pack.kova](D:/oss/kova-ui/x/tooling/web_drawn_pack.kova) 已经生成：

```text
app.<hash>.wasm
runtime.<hash>.mjs
web-drawn-manifest.json
cdn-headers.json
index.html
```

以及 Wasm 压缩相关文件和大小记录。

现有 [kova-ui-boot.src.mjs:183](D:/oss/kova-ui/web/runtime/kova-ui-boot.src.mjs#L183) 已包含 Streaming Compilation 启动和 fallback。

建议新增：

```text
web/runtime/kova-ui-sw.src.mjs
web/runtime/kova-ui-sw.mjs
web/runtime/kova-ui-pwa.mjs
```

打包器生成：

```text
sw.js
manifest.webmanifest
precache-manifest.json
```

缓存策略：

| 资源 | 策略 |
|---|---|
| 带哈希的 Wasm | Cache First |
| 带哈希的 Runtime | Cache First |
| Runtime 依赖模块 | 构建版本隔离 |
| HTML Shell | Network First + 离线回退 |
| Manifest | 重新验证 |
| 用户授权数据 | 默认不缓存 |
| SQL 结果 | 默认不缓存 |
| Token | 禁止进入离线缓存 |
| 终端输出 | 默认不缓存 |

发布时采用完整版本切换：

```text
下载新版本资源
    → 校验完整性
    → 完整缓存成功
    → 激活新版本
    → 清理旧版本
```

需要额外注意当前打包器会复制多个具有固定名称的 Runtime 模块，应统一纳入版本目录或递归资源摘要，避免新旧 JS 混用。

离线状态允许：

- 启动应用壳；
- 查看本地允许保存的草稿；
- 使用不依赖远程服务的功能；
- 展示明确的断线状态。

数据库写操作、审批和终端输入不得在离线状态中悄然排队执行。

继续遵守现有预算：

| 指标 | 现有预算 |
|---|---:|
| Wasm Brotli | ≤ 450 KiB |
| HTML Shell | ≤ 8 KiB |
| Glue | ≤ 35 KiB |
| 总压缩体积 | ≤ 550 KiB |

远程投屏模块按需加载，避免默认首屏承担 KRT Replay 的成本。

---

# 十三、Hybrid Island、中文输入与移动端表单

[x/ui/hybrid.kova:1049](D:/oss/kova-ui/x/ui/hybrid.kova#L1049) 已有：

```kova
pub struct HybridComponent[T] {
    pub measure: @no_suspend fn(T) -> Extent,
    pub surface: fn(T) -> CanvasProps,
    pub paint: fn(T, Extent) -> Result[Bytes, TapeError],
    pub island: Option[fn(T) -> UiNode] = None,
    pub alternative: Option[fn(T) -> UiNode] = None,
}
```

这提供了非常好的组合基础。

不过，现有 `island` 返回的是 `UiNode`，不能直接等同于浏览器的原生 DOM 表单控件。

建议新增 Host Input Island 适配。

## 13.1 适用边界

| 控件 | 推荐方式 |
|---|---|
| DataGrid | 全自绘 |
| SQL 编辑器 | 自绘 + IME Proxy |
| 终端 | 自绘 + IME Proxy |
| 普通文本输入 | 自绘 + 现有输入桥 |
| 密码输入 | 原生输入 Island |
| 手机号码、OTP | 移动端原生表单 Island |
| 日期选择 | 宿主 Picker 或完整替代控件 |
| 文件选择 | 宿主授权选择器 |
| 复杂中文长表单 | 按需启用原生编辑 Island |

## 13.2 输入契约

```kova
pub enum InputIslandKind {
    Text,
    Password,
    Numeric,
    Email,
    Search,
    Multiline,
    Date,
}

pub struct InputIslandSpec {
    pub component_id: u64,
    pub focus_generation: u64,
    pub value_revision: u64,
    pub kind: InputIslandKind,
    pub read_only: bool,
    pub max_utf8_bytes: i64,
}
```

由 Wasm 管理：

```text
表单布局
业务值
业务校验
提交
焦点归属
```

由浏览器管理：

```text
IME
Selection
软键盘
Autofill
系统输入辅助
候选窗
```

现有 [kova-ui-ime.src.mjs:423](D:/oss/kova-ui/web/runtime/kova-ui-ime.src.mjs#L423) 已处理：

```text
compositionstart
compositionupdate
compositionend
compositionFocusGeneration
```

应保留既有输入世代隔离与提交去重逻辑。

特别是远程场景：

```text
中文拼音预编辑
    → 本地显示

compositionend
    → 提交最终文本

业务层
    → 按字段或命令同步
```

避免每次拼音变化都产生网络请求。

移动端键盘弹出需要同步 Visual Viewport、Safe Area 和当前输入区域，确保表单滚动后视觉位置与真实输入控件一致。

---

# 十四、KRT1 矢量远程投屏演进

## 14.1 先判断现有 KRT1 能力

[x/ui/android_tape.kova](D:/oss/kova-ui/x/ui/android_tape.kova) 已经具备：

```text
KRT1_MAGIC
KRT1_VERSION = 1
KRT1_HEADER_BYTES = 32

KrtHeader
KrtEncoder
KrtDecodedCmd
KrtDecodeSummary

decode_krt1_header
decode_krt1_cmd_at
decode_krt1_summary
bridge_painter_tape_to_krt1

KaiEvent
encode_kai1
decode_kai1
```

绘制命令已经覆盖：

```text
Save / Restore
Transform
Clip
Rect / RoundedRect
Circle / Line
Shadow / Gradient
Text
Image
BackdropBlur
Path
Alpha
```

这是很有价值的跨端绘制协议基础。

但目前存在三个关键事实。

### 事实一：图片已经使用 8 字节 ID

[android_tape.kova:421](D:/oss/kova-ui/x/ui/android_tape.kova#L421)：

```kova
pub fn draw_image(
    mut self,
    image_id: u64,
    ...
)
```

所以资源传输升级的重点是赋予这个 ID 稳定的远程资源语义，并建立缓存协议。

### 事实二：已经有 DIRTY_RECT 标志，但缺少完整远程帧契约

存在：

```kova
KRT_FLAG_DIRTY_RECT
```

当前 `KrtHeader` 的 32 字节结构没有：

```text
frame_id
base_frame_id
surface_generation
damage_rect_list
resource_epoch
```

建议保持 KRT1 本体兼容，在外部增加 Remote Envelope。

### 事实三：Painter 桥接仍有保真缺口

在 [android_tape.kova:1161](D:/oss/kova-ui/x/ui/android_tape.kova#L1161) 后的转换逻辑中，部分 `OP_INNER_SHADOW`、`OP_CONIC_GRADIENT`、`OP_DRAW_PARAGRAPH_SPAN` 等分支进行了输入读取或跳过处理。

生产远控不能将未转换的绘制内容静默视为成功。

必须新增转换覆盖率、降级原因和画面一致性检查。

---

## 14.2 远程 Envelope

建议新增：

```text
x/ui/remote/envelope.kova
x/ui/remote/tape_encoder.kova
x/ui/remote/tape_replay.kova
```

```kova
pub enum RemoteFrameKind {
    KeyFrame,
    DeltaFrame,
    ResourceOnly,
    Reset,
}

pub struct RemoteFrameHeader {
    pub surface_id: u64,
    pub generation: u64,
    pub frame_id: u64,
    pub base_frame_id: u64,
    pub resource_epoch: u64,
    pub kind: RemoteFrameKind,
    pub damage_count: u32,
    pub tape_bytes: u32,
}
```

物理结构：

```text
KBF1
    RemoteFrameHeader
    DamageRect[]
    ResourceReference[]
    KRT1 Tape
```

这样 Android 当前 KRT1 的编码和解码仍可继续使用。

---

## 14.3 内容寻址资源缓存

新增：

```text
x/ui/remote/resource_cache.kova
```

建议协议：

```kova
pub enum RemoteResourceKind {
    Image,
    FontSubset,
    GlyphAtlas,
    RasterTile,
}

pub struct RemoteResourceRef {
    pub short_id: u64,
    pub kind: RemoteResourceKind,
    pub byte_size: u64,
    pub generation: u64,
}
```

### 工作流程

```text
Host 首次引用图片
    → 计算完整内容摘要
    → 建立 8B short_id 映射
    → ResourceManifest
    → Client 判断缓存
    → MissingResource
    → Host 传输资源
    → Client 校验并 ACK
```

后续帧：

```text
DRAW_IMAGE
    image_id = 8 Bytes
    geometry
    opacity
    fit_mode
```

8 字节 ID 用于帧内引用，完整摘要用于资源身份确认。

出现 ID 冲突时分配额外的会话内唯一映射，不能直接把短 ID 的相等当作内容相等。

### 缓存策略

| 资源 | 建议预算 |
|---|---:|
| Desktop Viewer | 128 MiB |
| Browser | 64 MiB |
| Mobile | 32 MiB |

采用 LRU 和正在使用资源的 Pin 机制。

资源淘汰后：

```text
Client → RESOURCE_EVICT
Host   → 下次重新提供资源
```

设备授权变化或会话关闭时，清理对应的敏感资源缓存。默认不跨用户持久化屏幕图片和字体纹理。

---

## 14.4 DamageRect 与 Delta Tape

[x/ui/hybrid.kova:66](D:/oss/kova-ui/x/ui/hybrid.kova#L66) 已有：

```text
DamageRectPx
ScrollBlitDesc
FrameTelemetry
FrameReceipt
BoundedSurfacePresenter
```

建议复用同一份损伤信息。

### 正确的差分单位

不要直接对两段 KRT1 原始字节做 diff。

绘制指令通常依赖之前建立的：

```text
Transform
Clip
Alpha
Save / Restore
Paint State
```

原始字节片段可能无法独立回放。

建议首先采用 **Damage 区域重放**。

```text
完整场景
    → 计算 Damage
    → 获取受影响的绘制节点
    → 为每个区域重建必要的绘制上下文
    → 独立产生可重放 KRT1
```

客户端维护持久化 Surface：

```text
Frame 100 KeyFrame
    ↓
Frame 101
    base = 100
    damage = 表格第 5 行

Frame 102
    base = 101
    damage = 编辑光标区域
```

客户端应用前检查：

```text
surface_generation 一致
base_frame_id 等于当前已应用帧
全部依赖资源已就绪
```

任一不满足时请求 KeyFrame。

### 滚动优化

对于 DataGrid、Terminal、日志列表，采用：

```text
ScrollBlit
    + 新暴露区域的 Delta Tape
```

例如向下滚动 20px：

```text
原画面整体位移
    + 底部新增 20px 的内容
```

无需重新发送整个屏幕。

### Full Repaint 策略

以下情况强制 KeyFrame：

- 首次连接；
- Surface Generation 变化；
- Resize / DPR 改变；
- Theme 改变；
- 资源世代失效；
- Base Frame 丢失；
- 设备图形上下文恢复；
- 字体布局版本变化；
- Damage 总面积超过建议初始阈值 50%；
- 差分编码成本超过关键帧。

阴影、模糊和跨区域混合效果需要扩展 Damage 边界。无法保证局部独立重放时升级为完整区域重绘。

慢消费者允许跳过中间视觉帧，但必须以最后已确认的基帧重新生成差分，或者直接发送关键帧。

---

## 14.5 跨 OS 字体度量漂移

这是 KRT1 能否用于生产远控的重要条件。

当前：

```kova
draw_text(
    x,
    y,
    max_w,
    font_size,
    rgba,
    weight,
    flags,
    text,
)
```

如果 Windows 使用 DirectWrite 排版，Web 使用浏览器默认字体重新测量，相同文本可能出现：

- 字宽不同；
- 中英文混排基线不同；
- 换行位置不同；
- Emoji 占位不同；
- 光标和选区位置偏移。

建议提供三档模式。

| 模式 | 实现 | 适用 |
|---|---|---|
| HostFont | 浏览器本地字体渲染 | 低精度预览 |
| PositionedGlyph | Host 决定文本位置和间距 | 默认精确投屏 |
| RasterTextRun | Host 输出局部文字纹理 | 字体不可用或复杂文字 |

新增：

```kova
pub struct PositionedGlyph {
    pub glyph_id: u32,
    pub x_fixed: i32,
    pub y_fixed: i32,
    pub advance_fixed: i32,
    pub cluster: u32,
}

pub struct TextRunRef {
    pub font_resource_id: u64,
    pub glyph_start: u32,
    pub glyph_count: u32,
    pub baseline_fixed: i32,
    pub layout_revision: u64,
}
```

统一使用固定精度坐标，例如 1/64 逻辑像素。

设计要求：

1. 由 Host 决定换行、字形位置和命中区域。
2. Viewer 不自行重新排版。
3. 支持分发且允许嵌入的字体可使用相同字体子集。
4. 无法取得一致字体或无法直接按 Glyph ID 绘制时，使用已授权的 Glyph Atlas 或局部文字栅格。
5. 不默认传输操作系统字体文件。
6. 复杂脚本、Emoji、字体 fallback 不允许悄然切换到错误度量。

尤其要注意浏览器 Canvas2D 不能普遍提供直接按底层字体 Glyph ID 绘制的统一能力，因此精准模式必须保留 Atlas 或 RasterTextRun 的实际落地路径。

---

## 14.6 反向输入与控制权

KAI1 已经包含触摸、按键、IME、尺寸、系统返回等事件类型。

建议新增 Remote Input Envelope：

```kova
pub struct RemoteInputHeader {
    pub surface_id: u64,
    pub generation: u64,
    pub observed_frame_id: u64,
    pub control_lease_id: u64,
    pub input_seq: u64,
    pub focus_generation: u64,
}
```

建立独占控制租约：

```text
Viewer
    → Request Control
    → Host Confirm
    → Control Lease
    → Authorized Input
    → Release / Revoke
```

关键规则：

- 默认只有观看权。
- 本地用户随时可以抢回控制权。
- 控制设备断开时释放按键和 Pointer Capture 状态。
- 过期画面上的危险操作需要重新确认。
- 输入只投递给被授权的应用 Surface。
- Clipboard、文件传输与输入权限独立。
- 密码、凭据、敏感字段在编码前进行遮罩或禁止投屏。
- 不允许通过视觉远控绕过 Service 的业务授权。

对于本地用户正处于中文输入状态的情况，远端合成输入必须尊重现有 IME 主权机制。

## 14.7 何时采用哪种远控

| 场景 | 语义级 B/S | KRT1 |
|---|:---:|:---:|
| DBX 百万行查询 | **首选** | 不推荐 |
| SQL 编辑 | **首选** | 可选 |
| 任务管理 | **首选** | 不需要 |
| 手机审批 | **首选** | 不需要 |
| 多用户独立操作 | **首选** | 不适合共享同一操作面 |
| 终端 | **首选语义流** | 可选 |
| 远程协助 | 可选 | **首选** |
| 查看真实桌面状态 | 不完整 | **首选** |
| 原生专属插件 | 需要 Fallback | **首选补充** |
| 应用异常现场复现 | 可选 | **首选** |

建议产品提供两个明确入口：

```text
打开远程工作台
查看 / 接管当前桌面
```

前者创建独立 Session，后者绑定已有 Desktop Surface。

---

# 十五、全链路可观测性

## 15.1 复用现有 TraceId

[x/app/service/http_adapter.kova:20](D:/oss/kova-ui/x/app/service/http_adapter.kova#L20) 已经定义：

```text
X-Kova-Trace-Id
X-Kova-Request-Id
X-Kova-Idempotency-Key
X-Kova-Deadline-Ms
X-Kova-Budget-Units
```

因此无需再设计平行的 Trace ID 系统。

建议新增：

```text
x/app/service/telemetry.kova
x/ui/kit/telemetry_badge.kova
```

现有 Onboarding 中有 [paint_telemetry_badge](D:/oss/kova-ui/x/ui/onboarding/flow.kova#L517) 绘制用例，可参考其视觉表现。通用跨端 `TelemetryBadge` 是本方案拟新增组件。

## 15.2 Trace 数据结构

```kova
pub enum ServiceStage {
    ClientInput,
    ClientQueue,
    Encode,
    Transport,
    ServerQueue,
    Authorization,
    Engine,
    Decode,
    Apply,
    Layout,
    Paint,
    Present,
}

pub struct StageSample {
    pub stage: ServiceStage,
    pub elapsed_us: u64,
    pub bytes: u64,
}

pub struct ServiceTraceSummary {
    pub trace_id: String,
    pub request_id: String,
    pub operation_id: String,
    pub rpc_count: u32,
    pub tx_bytes: u64,
    pub rx_bytes: u64,
    pub server_elapsed_us: u64,
    pub engine_elapsed_us: u64,
}
```

`x/app` 仅生成业务阶段数据；由 UI 适配器将其关联到 `FrameReceipt`。

```text
TraceId
    → RequestId
    → OperationId
    → StateRevision
    → FrameId
    → PresentReceipt
```

## 15.3 TelemetryBadge 展示

示意数据，非本次实测：

```text
┌────────────────────────────────────────────┐
│ Remote · WS                 RTT 120 ms    │
│                                            │
│ Local feedback     ██               8 ms  │
│ Encode             █                1 ms  │
│ Network            ████████████   120 ms  │
│ Server queue       █                3 ms  │
│ Engine             ███             24 ms  │
│ Decode + Apply     █                4 ms  │
│ Render             ██               9 ms  │
│                                            │
│ RPC 1     TX 612 B     RX 38 KiB          │
│ Confirmed 161 ms       Pending 0          │
└────────────────────────────────────────────┘
```

需要同时展示两个用户体验指标：

1. **Input → First Local Feedback**
2. **Input → Authoritative Confirmation → Present**

不能把 8ms 乐观反馈写成 8ms 业务完成。

### 跨机器时钟处理

客户端和服务器各自使用单调时钟计时。

```text
Client elapsed
Server elapsed
Engine elapsed
```

网络及中间开销可用客户端往返耗时减去服务端处理耗时估算。

除非存在经过验证的时钟同步，否则不能直接用不同机器的绝对时间戳相减。

Web 端只有 RAF 或提交回执时，应标记为绘制提交或呈现估计值，避免表述为实际屏幕扫描时间。

---

# 十六、弱网 CI 自动化门禁

## 16.1 测试矩阵

新增建议目录：

```text
tests/remote/
    scenarios/
    fixtures/
    reports/

scripts/
    check_remote_budget.py
    run_remote_network_matrix.py
```

测试脚本只作为开发与 CI 工具，不构成最终应用的运行时依赖。

| Profile | RTT | 丢包 | 用途 |
|---|---:|---:|---|
| Direct | 0 | 0 | 同进程基线 |
| Loopback | 实测 | 0 | 协议额外成本 |
| LAN | 10 ms | 0 | 局域网 |
| WAN | 120 ms | 2% | 强制门禁 |
| Mobile | 250 ms | 5% | 降级策略 |
| Disconnect | 断网 10 秒 | 100% | 续传 |
| Overflow | 超过 Journal 容量 | — | 快照重建 |

建议同时采用两类测试：

- 确定性 Fake Transport，验证重放、重复、延迟、快照、预算和生命周期。
- 真实网络仿真，CI 中使用隔离网络环境执行实际 TCP/WebSocket 流量测试。

真实网络测试中，通过两个方向分别配置 60ms 延迟实现约 120ms RTT，并明确记录丢包是按单方向还是双方向配置。

TCP 网络丢包会引起重传和队头阻塞，不能简单模拟成应用层直接丢弃 2% 的完整 WebSocket 消息。

## 16.2 RPC 次数预算

建议以业务动作作为统计单位。

| 业务动作 | RPC 上限 |
|---|---:|
| 打开连接列表 | 1 |
| 打开数据库 Schema 首屏 | 2 |
| 执行 SQL 并显示首屏 | 2 |
| 已缓存表格滚动 | 0 |
| 跨越一个缺失数据页 | 1 |
| 跳转到第 500,000 行 | 1 个窗口请求 |
| 修改普通任务字段 | 1 |
| 保存 100 行批量编辑 | 1 个批次，超过帧预算时按分片计 |
| 切换已加载 Tab | 0 |
| 输入拼音预编辑 | 0 |

视口预取、重试、ACK 和心跳独立分类，均要记录真实网络次数和字节数，避免将调用从 HTTP 移到 WebSocket 后绕过预算。

### N+1 回归测试

对同一业务流程分别加载：

```text
10 rows
100 rows
1,000 rows
1,000,000 rows
```

固定视口和业务动作。

如果首屏 RPC 次数随着总行数线性增加，直接判定失败。

## 16.3 性能验收目标

固定测试硬件、浏览器版本、DPR、页面规模和引擎耗时基线后执行。

| 指标 | 建议门禁 |
|---|---:|
| Direct JSON 序列化 | 0 B |
| Direct HTTP / IPC | 0 次 |
| 120ms RTT 下本地点击反馈 P95 | ≤ 33 ms |
| 已缓存滚动交互 P95 | ≤ 33 ms |
| 60Hz 可见滚动帧 P95 | ≤ 16.7 ms |
| 普通单 RPC 确认 P95 | ≤ 350 ms，固定轻量 Engine |
| 断网恢复后增量收敛 | ≤ 3 秒，窗口内 |
| 窗口外快照收敛 | ≤ 5 秒，限定快照大小 |
| 空闲重绘 | 0 次/分钟 |
| 离线静止状态应用主动轮询 | 0 |
| 在线静止状态 CPU | 建议 ≤ 0.1% 单核等效，长窗口测量 |
| 单表客户端缓存 | ≤ 配置预算 |
| 跨 Session 数据串扰 | 0 |
| 可靠 Patch 静默丢失 | 0 |

对于丢包导致的长尾，还要记录 P99、最大延迟和失败率，不能只依赖 P95。

## 16.4 报告证据

每个门禁结果都必须记录：

```text
Source Revision
Dirty Workspace Digest
Compiler Version
Compiler Digest
Application Artifact SHA256
Browser Version
Network Profile
Measurement Origin
TraceId
RequestId
FrameId
Frame Generation
Cold / Warm
Actual RPC Count
Actual Bytes
```

按照当前 AGENTS.md 的要求：

- 热启动和独立冷启动分别执行；
- 任一分支失败都保留原始失败；
- 没有真实运行证据时标记 `UNMEASURED`；
- 不允许把计划调用次数或模拟计数写成真实验收通过。

---

# 十七、精确工程文件清单

以下路径相对于 `D:\oss\kova-ui`，全部是建议新增项，本次没有实际创建。

## 17.1 `x/app/service` 生产运行时

| 新文件 | 职责 | 阶段 |
|---|---|---|
| `x/app/service/session.kova` | Session、Device、生命周期 | M1 |
| `x/app/service/policy.kova` | 操作级授权、能力交集 | M1 |
| `x/app/service/telemetry.kova` | RPC 与阶段统计 | M1 |
| `x/app/service/stream.kova` | 订阅、ACK、Credit | M2 |
| `x/app/service/journal.kova` | 有界增量记录 | M2 |
| `x/app/service/snapshot.kova` | 快照生成与恢复状态机 | M2 |
| `x/app/service/optimistic.kova` | 乐观意图与冲突协调 | M2 |
| `x/app/service/viewport.kova` | 标准视口协议 | M2 |
| `x/app/service/column_batch.kova` | 平坦列式数据结构 | M2 |
| `x/app/service/binary_frame.kova` | KBF1 编码与预算 | M2 |
| `x/app/service/idempotency.kova` | 操作结果与幂等记录 | M2 |

## 17.2 `x/app/transport` 传输与远程服务

| 新文件 | 职责 | 阶段 |
|---|---|---|
| `x/app/transport/transport.kova` | 传输能力及公共类型 | M2 |
| `x/app/transport/channel_adapter.kova` | 本地类型化流 | M2 |
| `x/app/transport/ws_adapter.kova` | WebSocket 适配 | M2 |
| `x/app/transport/sse_adapter.kova` | SSE 下行和 ACK | M2 |
| `x/app/transport/gateway.kova` | 统一网关与连接管理 | M3 |
| `x/app/transport/pairing.kova` | 配对生命周期 | M3 |
| `x/app/transport/device_registry.kova` | 设备授权与吊销 | M3 |
| `x/app/transport/session_auth.kova` | 会话认证及续期 | M3 |
| `x/app/transport/file_grant.kova` | 受控文件句柄 | M3 |
| `x/app/transport/relay.kova` | 可选中继适配 | M4 |
| `packages/app-transport/mod.kova` | 传输包清单 | M2 |
| `packages/app-transport/src/lib.kova` | 包入口 | M2 |

## 17.3 UI 与 Web 运行时

| 新文件 | 职责 | 阶段 |
|---|---|---|
| `x/ui/surfaces/viewport_cache.kova` | SWR 与分页缓存协调 | M2 |
| `x/ui/kit/telemetry_badge.kova` | 通用耗时条 | M2 |
| `x/ui/kit/keymap_profile.kova` | Desktop / Browser / Mobile | M3 |
| `x/ui/runtime/window_presentation.kova` | 窗口降级策略 | M3 |
| `x/ui/runtime/floating_portal.kova` | 可拖拽浮动窗口 | M3 |
| `x/ui/runtime/input_island.kova` | 宿主输入控件契约 | M3 |
| `web/runtime/kova-ui-service.src.mjs` | 浏览器网络服务桥 | M2 |
| `web/runtime/kova-ui-service.mjs` | 发布版网络服务桥 | M2 |
| `web/runtime/kova-ui-island.src.mjs` | DOM 输入桥 | M3 |
| `web/runtime/kova-ui-island.mjs` | 发布版输入桥 | M3 |
| `web/runtime/kova-ui-sw.src.mjs` | Service Worker 源实现 | M3 |
| `web/runtime/kova-ui-sw.mjs` | 发布版 Service Worker | M3 |
| `web/runtime/kova-ui-pwa.mjs` | 安装及更新协调 | M3 |

## 17.4 矢量远控

| 新文件 | 职责 |
|---|---|
| `x/ui/remote/envelope.kova` | KRT 远程帧头 |
| `x/ui/remote/resource_cache.kova` | 内容寻址资源表 |
| `x/ui/remote/damage_plan.kova` | Damage / ScrollBlit 计划 |
| `x/ui/remote/tape_encoder.kova` | 远程关键帧和差分帧 |
| `x/ui/remote/tape_replay.kova` | 回放状态机 |
| `x/ui/remote/text_run.kova` | 字形定位和度量 |
| `x/ui/remote/input_gate.kova` | 控制租约和输入隔离 |
| `x/ui/remote/mirror_session.kova` | 投屏生命周期 |
| `web/runtime/kova-ui-krt.src.mjs` | Browser KRT Replay |
| `web/runtime/kova-ui-krt.mjs` | 发布版本 |

## 17.5 工具链与测试

```text
x/tooling/service_gen.kova
x/tooling/remote_budget.kova

tests/pure_kova/test_service_typed_direct.kova
tests/pure_kova/test_service_session.kova
tests/pure_kova/test_service_stream.kova
tests/pure_kova/test_service_journal.kova
tests/pure_kova/test_service_snapshot.kova
tests/pure_kova/test_service_optimistic.kova
tests/pure_kova/test_service_binary_frame.kova
tests/pure_kova/test_service_viewport.kova
tests/pure_kova/test_remote_policy.kova
tests/pure_kova/test_remote_resource_cache.kova
tests/pure_kova/test_remote_delta_tape.kova
tests/pure_kova/test_remote_input_lease.kova

scripts/check_remote_budget.py
scripts/run_remote_network_matrix.py

docs/service-runtime.md
docs/service-stream-protocol.md
docs/service-binary-frame.md
docs/remote-control.md
docs/remote-krt.md
```

---

# 十八、现有文件改动点

| 现有文件 | 建议改动 |
|---|---|
| [mod.kova](D:/oss/kova-ui/mod.kova) | 增加包、生成工具及测试目标 |
| [packages/app-sdk/mod.kova](D:/oss/kova-ui/packages/app-sdk/mod.kova) | 纳入生产级 Headless Runtime |
| [packages/ui-dev/mod.kova](D:/oss/kova-ui/packages/ui-dev/mod.kova) | 移交生产模块，保留生成与开发工具 |
| [runtime.kova](D:/oss/kova-ui/x/app/service/runtime.kova) | 扩展 Trace 和授权上下文关联 |
| [ir.kova](D:/oss/kova-ui/x/app/service/ir.kova) | 增加 Streaming、Transport、Capability 元数据 |
| [compat.kova](D:/oss/kova-ui/x/app/service/compat.kova) | 增量协议兼容性 |
| [codegen.kova](D:/oss/kova-ui/x/app/service/codegen.kova) | 分文件生成、有状态 Handler、流绑定 |
| [http_adapter.kova](D:/oss/kova-ui/x/app/service/http_adapter.kova) | 区分协议 Header 与可信身份上下文 |
| [service.kova](D:/oss/kova-ui/x/app/service/service.kova) | 分离运行时与生成工具依赖 |
| [scope.kova](D:/oss/kova-ui/x/app/scope.kova) | 优先保持现有 API，通过 Session 层组合 |
| [plugin/registry.kova](D:/oss/kova-ui/x/app/plugin/registry.kova) | 统一授权、隔离 ViewSession |
| [plugin/http_projection.kova](D:/oss/kova-ui/x/app/plugin/http_projection.kova) | 使用服务端可信 Principal |
| [data_grid_state.kova](D:/oss/kova-ui/x/ui/surfaces/data_grid_state.kova) | SWR、平坦行缓存、窗口更新 |
| [data_grid_v2.kova](D:/oss/kova-ui/x/ui/kit/data_grid_v2.kova) | 视口与请求协调 |
| [hybrid.kova](D:/oss/kova-ui/x/ui/hybrid.kova) | 增加远程 FrameReceipt 适配和 Island 桥 |
| [android_tape.kova](D:/oss/kova-ui/x/ui/android_tape.kova) | 补全桥接保真度与转换报告 |
| [input_bindings.kova](D:/oss/kova-ui/x/ui/kit/input_bindings.kova) | 引入 KeymapProfile |
| [window_shell.kova](D:/oss/kova-ui/x/ui/window_shell.kova) | 保留 Native 实现，向上提供窗口能力 |
| [web_drawn_pack.kova](D:/oss/kova-ui/x/tooling/web_drawn_pack.kova) | PWA 和版本化资源打包 |
| [web-self-drawn.md](D:/oss/kova-ui/docs/web-self-drawn.md) | 增补远程与离线扩展边界 |

---

# 十九、Kova 0.5.0 工程约束

## 19.1 禁止嵌套动态所有权

建议统一：

```text
Vec[Descriptor]
+
Bytes
```

或者：

```text
Vec[Descriptor]
+
Vec[Value]
```

Descriptor 保存：

```text
start
count
offset
length
generation
```

这一模式已经可以从现有 `ServiceIr`、`MethodDefIndex`、`ServiceView` 的平坦索引设计中借鉴。

需要注意，当前 `DataWindowStore` 是 `Vec[DataRowRecord]`，而 `DataRowRecord` 内部持有 `Vec[String]`。如果严格执行本次要求的“无间接 Vec-in-Vec”，应同步将其迁移为行描述符加扁平单元格存储。

## 19.2 禁止循环字符串累加

统一采用：

```kova
let mut b = Buf.new()

for i in 0..count {
    b.push_str(...)
}

return b.finish()
```

二进制数据使用 `Bytes` 或预留容量的连续缓冲区。

## 19.3 严格所有权

```text
@unique ColumnBatch
    → move 给传输或缓存所有者
    → 通过切片进行短期读取
    → 生命周期结束后释放
```

规定：

- 不跨异步边界保存临时切片。
- 不让 UI 继续持有已经回收的 Frame Buffer。
- 同一份可变 Engine 状态由单一所有者修改。
- 大型 Worker 通过所有权移动或受控共享句柄交付。
- 所有失败分支释放资源和 WorkTicket。

## 19.4 零外部 DLL

目标定义为不要求用户额外安装或携带第三方动态库。

允许使用既有操作系统能力，包括 Windows Direct2D、DirectWrite、WIC 和系统提供的运行时服务。

新增协议、缓存、视口、状态机优先纯 Kova。

压缩和安全传输仅采用满足当前交付约束的成熟实现，能力不可用时通过协商降级或关闭相应功能。

## 19.5 `x/app` 零 `x/ui` 依赖

强制依赖方向：

```text
x/ui
  ↓
x/app/service
  ↓
x/app/scope
```

以及：

```text
x/app/transport
  ↓
x/app/service
```

以下类型只能存在于 UI 层：

```text
UiNode
Painter
FrameReceipt
DamageRectPx
GridWindow2D
WinEventC
```

服务层对应使用：

```text
ViewportWindow
StatePatch
ServiceTraceSummary
BinaryFrameHeader
```

增加 CI 导入图检查，包含传递依赖，确保 Headless Engine 不需要链接 UI、窗口、渲染和开发工具。

---

# 二十、M1–M4 实施路线

我建议严格按照依赖顺序推进。

```mermaid
gantt
    title 建议实施路线
    dateFormat YYYY-MM-DD
    axisFormat %m-%d

    section M1
    包分层与Typed Direct       :a1, 2027-01-04, 10d
    DBX Engine与Session拆分    :a2, after a1, 8d

    section M2
    Stream与Snapshot           :b1, after a2, 12d
    Binary与Viewport           :b2, after a2, 15d
    弱网门禁                   :b3, after b1, 7d

    section M3
    Gateway与设备授权          :c1, after b3, 12d
    Wasm与PWA体验              :c2, after b2, 15d

    section M4
    KRT资源与差分              :d1, after c1, 15d
    字体与远程输入             :d2, after d1, 10d
```

日期仅为依赖关系示意，不是承诺排期。

## M1：真正的业务同构

**建议投入 2–3 个工程周。**

工作项：

1. 修正 `app-sdk` 与 `ui-dev` 模块归属。
2. Service IR 成为唯一契约。
3. Codegen 自动生成 Typed Client 和 Handler。
4. DBX 拆分 Engine、Session、ViewState。
5. 将八个既有业务方法逐步迁移出 JSON Direct。
6. 建立真实序列化统计。
7. 保留旧 HTTP 接口作为迁移适配层。

验收：

| 指标 | 门禁 |
|---|---:|
| DBX 原有八个业务方法 | 8/8 类型化 |
| Direct JSON | 0 B |
| Direct HTTP / IPC | 0 |
| Direct / HTTP 业务结果 | 一致 |
| 连续生成相同输入 | 字节级一致 |
| 两个 Session 独立操作 | 互不影响 |
| `x/app` 导入 `x/ui` | 0 |

**M1 未完成，不建议开始大规模改造投屏。**

## M2：实时流、大数据与弱网体验

**建议投入 3–4 个工程周。**

工作项：

1. Channel、WebSocket 和 SSE 的订阅抽象。
2. Journal、Resume、Snapshot。
3. Optimistic UI 和 Mutation Receipt。
4. KBF1 与 ColumnBatch。
5. ViewportWindow 与 DataWindowStore SWR。
6. Trace 和 RPC Budget。
7. 真实网络仿真测试。

验收：

| 指标 | 门禁 |
|---|---:|
| 百万行首屏 | 不全量传输 |
| 百万行跳转 | 1 个窗口请求 |
| 缓存内滚动 | 0 RPC |
| 120ms RTT 点击反馈 P95 | ≤ 33 ms |
| 重复投递 | 业务结果不重复 |
| Journal 溢出 | 自动 Snapshot 收敛 |
| Slow Consumer | 内存有界 |
| 100 次断线恢复 | 最终状态一致 |

## M3：生产级语义远控与浏览器体验

**建议投入 3–4 个工程周。**

工作项：

1. 设备配对、授权及吊销。
2. 统一 Gateway。
3. Service、Plugin、MCP 权限收敛。
4. Browser-Safe Keymap。
5. Floating Portal。
6. 中文 IME 与 Input Island。
7. PWA 安装及离线应用壳。
8. Tailscale 等受控访问环境。
9. DBX 真实 Wasm 工作台。

验收：

| 指标 | 门禁 |
|---|---:|
| 并发独立 Session | ≥ 20，固定基准环境 |
| Session 数据串扰 | 0 |
| 设备吊销对在线连接生效 | ≤ 2 秒 |
| 浏览器加载原生动态库 | 0 |
| 任意文件路径能力 | 0 |
| 中文组合输入重复提交 | 0 |
| 已缓存 PWA 离线启动 P95 | ≤ 1 秒 |
| 默认首屏压缩体积 | ≤ 550 KiB |
| Web 应用冷启动 | 继续满足现有 5 秒目标 |

M3 完成后就具备独立交付语义级 Remote Control 的条件。

## M4：KRT1 画面级远控

**建议投入 4–6 个工程周。**

工作项：

1. 远程帧 Envelope。
2. 资源摘要交换与缓存。
3. Damage Rectangle 差分。
4. ScrollBlit。
5. 字体与 Glyph Atlas。
6. Remote Input Lease。
7. 敏感区域遮罩。
8. 断线关键帧恢复。
9. 按实际产品需要评估 E2EE Relay。

验收：

| 指标 | 门禁 |
|---|---:|
| 相同资源已 ACK 后重复发送 | 0 B，未淘汰期间 |
| 静止画面绘制数据 | 0 B/s，不含心跳 |
| 局部更新传输量 | 比完整帧减少 ≥ 80%，固定场景 |
| 丢失 Base Frame | 自动恢复 |
| 不支持的绘制命令 | 100% 明确降级或拒绝 |
| 文本布局漂移 | 精准模式 ≤ 1 逻辑像素 |
| 未授权输入 | 0 |
| 控制权吊销后残留按键 | 0 |
| 关键帧与独立完整渲染 | 通过图像差异门禁 |

整体初步估算为 **12–17 个工程周**，未包含完整商业化 Relay 运维体系、额外数据库驱动改造及外部合规评审。实际工期仍需要通过 M1 的生成器编译和 DBX Engine 拆分结果校正。

---

# 二十一、最终架构决策

建议将以下八项确立为 Kova UI 后续架构约束。

| ADR | 决策 |
|---|---|
| ADR-001 | 一个应用实例只有一个权威业务 Engine |
| ADR-002 | Native Direct 使用强类型直传，RPC JSON 为零 |
| ADR-003 | 控制面 JSON，大数据面 KBF1 |
| ADR-004 | 所有远程流支持 Cursor、背压和 Snapshot |
| ADR-005 | Session 是身份与资源隔离边界 |
| ADR-006 | 浏览器默认运行本地 Wasm 交互运行时 |
| ADR-007 | KRT1 保持现有基础 ABI，通过外层 Envelope 扩展 |
| ADR-008 | 真实弱网、调用预算和独立冷启动进入 CI |

**我最推荐的第一条实际落地链路是 DBX 的 `query`。**

将它完整改造成：

```text
Desktop / Browser
        │
        ▼
Typed QueryRequest
        │
        ▼
Generated Service Client
        │
        ▼
Session + Policy
        │
        ▼
DbxEngine.open_query()
        │
        ├── QueryOpened
        ├── QueryProgress Stream
        └── QueryCursor
                 │
                 ▼
           ViewportWindow
                 │
                 ▼
            ColumnBatch
                 │
                 ▼
          DataWindowStore
                 │
                 ▼
             DataGrid
```

这一条链路可以同时验证：

- 强类型 Direct；
- 构建期 Codegen；
- 多会话隔离；
- 真实数据库资源所有权；
- 实时查询进度；
- 取消与断线恢复；
- 百万行虚拟表格；
- 二进制传输；
- 120ms 弱网体验；
- 全链路 Trace。

等这条链路真正跑通并通过门禁，再将同一套基础设施推广至任务管理、终端、插件与矢量远控。

**这是当前 Kova UI 从跨端绘制框架演进为生产级跨端应用运行时，投入产出比最高的一条路线。**

---

# 二十二、ADR-009 与 ADR-010 补充约束

## ADR-009：Rich-Client / Thin-Server 放置规则

将纯本地交互、缓存视图计算与编辑态草稿留在客户端（0ms 本地响应、0 RPC）；仅将宿主/网络必需 I/O、权威鉴权/RBAC/安全策略及重算力/大数据窗口切片/密钥代理留在 Thin Server。

| 能力 | `kova-dbx` 归属 | `kova-task` 归属 | 原因 |
|---|---|---|---|
| UI 状态、Tab、选中、悬停、滚动、主题、布局、动画 | **Client** (`DbxViewState`) | **Client** (`TaskUiModel` / UI slice) | 0ms 本地交互，0 服务端带宽 |
| 已缓存窗口 Sort / Filter / Search | **Client** (`SwrDataWindowStore`) | **Client** (`filter_processes`, `filter_ports`, `sort_processes`) | 即时 0-RPC 响应 |
| SQL 词法高亮、格式化、补全（基于同步 catalog） | **Client** (`x/dbx/sql/*`) | N/A | 0ms 按键延迟 |
| Staging Diff 编辑与 `Preview SQL` 生成 | **Client** (`StagingBuffer` 草稿 + 本地 SQL 生成) | N/A | 仅显式提交时由服务端校验并落库 |
| ER 布局/缩放/导出、图表、Keymap、Floating Portal | **Client** (`er_graph`, `chart_view`, `browser_adapt`) | **Client** (`renderer`, `mini_hud`, `browser_adapt`) | 纯本地渲染与几何计算 |
| SWR 缓存、乐观投影、输入校验 | **Client** (`SwrDataWindowStore`, `OptimisticLedger`) | **Client** (`OptimisticLedger`) | 120ms RTT 下 P95 `<= 33ms` 反馈 |
| DB TCP/TLS、SQLite/DuckDB 磁盘 I/O、SSH 隧道、DPAPI 密钥库、`plugin_rpc` | **Thin Server** (`DbxEngine`) | N/A | 宿主/网络必需 I/O 与密钥隔离 |
| OS 进程/端口/CPU/RAM/磁盘/GPU/文件锁 PAL 与 `kill_process` / `set_priority` / `close_tcp` | N/A | **Thin Server** (`TaskEngine`) | 宿主操作系统调用 |
| 设备配对、Token 轮换、即时吊销、RBAC、`PROD` 保护、MCP 审批、多会话 Delta 广播 | **Thin Server** (`DbxGateway`) | **Thin Server** (`TaskGateway`) | 权威安全与多会话一致性 |
| 1M 行查询执行与 `ViewportWindow` `KBF1` 切片、跨库迁移执行、HTTPS LLM 代理 | **Thin Server** (`DbxEngine`) | **Thin Server** (`TaskEngine` viewport slice) | 重算力 / 大数据 / 密钥保护 |

## ADR-010：Wasm 分包按需加载（`kova.wasm.chunks.v1`）

| 规则 / 门禁 | 约束值 | 说明 |
|---|---:|---|
| 清单格式 | `kova.wasm.chunks.v1` | `GET /assets/chunks/manifest.json` (`Cache-Control: no-cache`) |
| 不可变内容寻址 URL | `Cache-Control: public, max-age=31536000, immutable` | SHA-256 哈希命名 `<chunk>.<sha12>.wasm` + SRI 校验 |
| `Boot` 首包压缩体积 | `<= 250 KiB` (`256000 B`) | 仅包含启动内核与首屏必要逻辑 |
| 单个 `Lazy` 分包压缩体积 | `<= 150 KiB` (`153600 B`) | `IdlePrefetch` 或 `OnDemand` 加载 |
| `Boot + glue` 总压缩体积 | `<= 550 KiB` (`563200 B`) | 严守首屏加载预算 |
| 依赖 DAG | Kahn 拓扑排序 + 环检测 | 加载前自动解析依赖，拒绝循环依赖 |
| 加载优先级 | `Boot` / `IdlePrefetch` / `OnDemand` | 并发请求去重、CacheStorage 复用、`requestIdleCallback` 闲时预取、指数退避重试 |
| `kova-dbx` 六包划分 | `boot-core`, `chunk-er`, `chunk-charts`, `chunk-diff-ddl`, `chunk-nosql-stream`, `chunk-onboarding` | 通过 `x.ui.chunk_loader` 与 `web/runtime/kova-ui-chunk-loader.mjs` 协作 |
