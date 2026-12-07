# ADR-N1：Native Binary Package、C ABI 与供应链合同（KOV-932）

## 1. 背景与决策
遵循 **Kova First / C ABI Only / Binary Dependency First** 原则，所有外部原生依赖（SDL3、wgpu-native、HarfBuzz、FreeType，以及终端可选 libghostty-vt）必须通过预编译二进制产物分发，日常 Kova 构建严禁隐式调用 Cargo、Zig、CMake、Make 或任何外部语言编译器。

## 2. 复用边界
- 复用 **I-8 Registry、签名与 CAS**，不另造第二套包管理器。
- 复用 **KOV-35** 编译期 hermetic C 头文件导入（`header_digest` 强绑定）。
- 复用 **KOV-427/428/429** FFI 四分类与 owner lifecycle；严禁直接调用 Rust ABI 或 C++ ABI。

## 3. Fail-Closed 消费合同
消费者阶段仅允许执行 `download -> verify -> extract -> link`：
1. 缺失目标 `target_triple` -> 拒绝构建（`MissingTargetTriple`）。
2. `abi_revision` 或 `header_digest` 不匹配 -> 拒绝构建（`AbiRevisionMismatch` / `HeaderDigestMismatch`）。
3. 签名缺失或校验失败 -> 拒绝构建（`InvalidSignature`）。
4. `allow_implicit_source_build == true` -> 拒绝构建（`ImplicitForeignBuildForbidden`）。

## 4. 链接与 CAS 策略
- Debug 模式优先 `dynamic-debug-resident` 以降低链接延迟；Release 按平台选用 `static-release` 或 `controlled-dynamic-release`。
- CAS 强制原子写入、跨 worktree 锁、离线镜像与回滚。
