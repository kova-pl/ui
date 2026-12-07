# ADR-G1：类型安全 WebGPU / C ABI 与资源状态机（KOV-934）

## 1. 核心约束
- Native 侧仅通过预编译 `wgpu-native` C ABI 访问 GPU，浏览器侧保留独立 JS WebGPU 后端；两套后端共享 Kova 强类型对象模型（Instance/Adapter/Device/Queue/Buffer/Texture/Surface/Encoder/Frame）。
- 所有 C handle 使用 `GenHandle { raw_ptr, generation, owner_thread }` 包装，防止悬空句柄与代际 ABA。
- **回调安全**：C ABI 回调 trampoline 严禁在外部线程栈上直接恢复 Kova 协程，必须仅将 `EnqueuedGpuCallback` 入队，由主事件循环/调度器消费。

## 2. 强制拒绝的负例
1. `DoublePresent`：对未 acquire 或已 present 的帧重复 present。
2. `DeviceLost` / `DeviceDestroyed`：对已失效设备执行 acquire/present/map。
3. `BufferMapConflict`：对处于 `MapPending` / `MappedRead` / `MappedWrite` 的 buffer 再次 map。
4. `DirectCoroutineResumeForbidden`：回调企图 inline 恢复协程。
