# UI 开发体验验收 U1–U8

在 macOS arm64 使用 [锁定的编译器与 SDK](desktop-sdk.md)。开发标识为
`0.5.1-dev-u18`，编译器仍报告 0.5.0。请使用新安装目录。旧安装遗留的
`core/atomic.kova` 会和 `runtime/atomic.kova` 重复定义原子类型。
回归程序只需同时导入 `std.mem` 和 `std.iter.par`，无需导入 UI。

## 从一个页面开始

业务开发者先看 [表单](binding.md)、[组件](view.md) 和 [异步请求](latest.md)。
[筛选页](../tests/pure_kova/test_public_filter.kova) 是独立开发者只读这三份文档、
使用安装包完成的练习，整理后保留为可执行测试。它分开管理正在编辑的草稿与点击
Apply 时的快照。连续提交 Ada 后再输入 Unapplied，后台仍应收到 Ada。
旧页面发出的结果 7 不得覆盖新页面的 Users (2)。

第一次尝试时，开发者在宿主重复保存了输入，因为事件闭包无法把字符串带回。
现在事件内用 `ctx.get`，事件结束后用 `scope.read(request.signal())`。
跨作用域、已关闭或在事件派发期间读取返回 None。宿主接受任务后才清空请求。
这个显式步骤使拒收和重试可见，但业务仍然需要手写交接。不要让工作线程持有
页面或图，也不要把字符串句柄当作任意长寿命的所有权副本。

## 框架维护边界

| 阶段 | 实现和验证入口 |
| --- | --- |
| U1 | 普通包用 `kova check ./...`，导出对象和工具用完整 Release 构建，安装包另用 `tests/pure_kova/test_desktop_sdk_contract.kova`。三者检查不同边界。 |
| U2 | [State、Signal](binding.md) 分开读写权限，[Controller](widget-controller.md) 集中处理校验和同步通知。 |
| U3 | 页面不依赖单元素 Vec 或 UnsafeCell。可变槽和内部指针仍存在于图、控件及平台适配实现，生命周期由宿主管理。 |
| U4 | UiScope 挂载状态、事件和订阅。关停后旧事件不得写回，独立订阅可以提前取消。 |
| U5 | [RefreshHost](latest.md) 接收 run_latest，宿主驱动 frame 和 shutdown。[所有权测试](../tests/pure_kova/test_owned_jobs.kova) 检查拒收、取消和退出清理。 |
| U6 | [组件构造器](view.md) 组合文本、输入和按钮。手写宿主仍需知道如何把控件事件路由给节点。 |
| U7 | [行高测量](parallel-ui.md) 仅并行处理不可变文本，合并后在 UI 线程更新索引。测量不包含绘制。 |
| U8 | [桌面验收](business-desktop.md) 使用原生 AppKit 控件和独立 Kova 进程。覆盖收件箱、表单、十万行虚拟列表、关闭和重挂。GPU、系统输入法和其他平台不在该验收范围。 |

编译器的借用、捕获和切片检查对普通程序同样适用。没有给 UI 增加编译器权限。
`@no_suspend` 会约束回调调用链，建议在普通函数中做有可能挂起的处理。
RefreshHost 的结果需满足 Bindable、Send 和 Copy，不能把任意拥有资源的对象直接当作结果。

## 复验

从仓库根目录使用同一套 SDK 的 bin/kova 和 KOVA_SDK_DIR，AppKit 需要图形会话。

```sh
export KOVA_BIN="$KOVA_SDK_DIR/bin/kova"
export PATH="$KOVA_SDK_DIR/bin:$PATH"
"$KOVA_BIN" check ./...
kova build --release -Dbusiness=true -Dinbox=true
kova build --release -Ddesktopsdk=true
"$KOVA_BIN" test tests/pure_kova/test_desktop_sdk_contract.kova
python3 tests/pure_kova/test_app_scopes.kova "$KOVA_BIN"
kova run tests/pure_kova/test_public_filter.kova --verify-llvm --sanitize=mem
python3 tests/pure_kova/test_dogfood_u16_workspace.kova kova-out/business-report
ctest --test-dir build --output-on-failure
```

每次桌面验收指定一个新目录。保留两次启动的截图、逐帧日志和二进制摘要。
分别记录行高计算、事件到显示的时间、4K 文本流尾延迟和开发时编译延迟。
高并发构建会显著扰动尾延迟。保留失败样本，不能用一次通过代表稳定达标。

## macOS arm64 实测记录

桌面验收使用 UI `565734b`、编译器 SDK `31a509e26` 和 Release 二进制
`9ec60918b319bc34313ebb9369b9e44afd9122a354dca86396f12d671495509b`。
两次新进程启动均完成第 39 帧，1400×1200 内容截图的 SHA-256 相同。
48 次翻页从操作到宿主显示的中位时间为 1.011 ms，不含物理显示器扫描时间。

同一台 M2 Max 上使用上述 stage3 二进制和同步读取注解变更前的标准库，
按 [U7 计时方法](parallel-ui.md) 运行 660 组对照，每一行高度均逐位一致。
每个规模报告 60 次测量的中位数，单位 ms。测试期间一分钟系统负载约为 10。

| 输入 | 串行 | 固定四个工作线程 | 自适应 |
| --- | ---: | ---: | ---: |
| 64 行活动记录 | 0.021 | 0.078 | 0.021 |
| 8,192 行活动记录 | 2.618 | 1.286 | 2.607 |
| 16,384 行活动记录 | 5.352 | 2.226 | 2.214 |
| 100,000 行活动记录 | 32.383 | 11.613 | 11.478 |
| 100,000 行单字节文本 | 0.924 | 2.479 | 0.924 |

4K AgentStream 增量构建连续 20 轮通过，每轮 120 次更新。各轮 p50 的中位数
167 µs，p99 的中位数 294 µs，最差一轮 p99 为 488 µs，无缓存淘汰。
并行构建时另一次 CTest 的 p99 为 1,605 µs，未满足 1 ms 门槛。
这些数据不保证任意负载下稳定达标，也不能推出整个应用加速了同样倍数。

### 集成复测

UI 截至 `36b3d0d` 的 120 个 CTest 项目均有通过记录。首次分两批执行，
51 项中失败 1 项，69 项中失败或超时 8 项。修复、重新配置和串行复测后，
按同名测试的最后一次结果汇总，不代表同一提交单次全绿。
安装包的 106 个文件通过清单与内容核验，隔离消费测试完整通过。
包检查覆盖 175 个源文件的 151 个入口和 12 个样例。收件箱验证包含 48 次
清理顺序检查及 14 个拒绝用例，内存检查在修复有界容器读取后分段完成。

使用 CI 锁定的 Python mcp 1.26.0 运行以下命令。

```sh
python3 tests/pure_kova/test_kov1517_causal_mcp.kova kova-out/bin/kova-ui kova-out/bin/kova_ui_dev_host
```

真实按钮点击改变了 20 个节点中的 2 个，包含计数文字。6 次源码刷新报告
编译 p50 为 3,274.721 ms，超过 1,500 ms 目标。CDP 批次的 layoutUs 和
paintUs 由宿主将一次合帧耗时平分得到，不能单独用于定位布局或绘制瓶颈。
布局传参已改用位标志，原先递归传入多个布尔字段丢值的根因仍待最小复现。
