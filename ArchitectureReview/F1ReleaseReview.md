# F1 · 渲染版本收尾与异常复核

本页复核截至 C5 的实现和实测。这里的 F1 指版本收尾，原始架构清单中的同名条目指场景变更日志。历史规划见[优化方案](OptimizationPlan.md)，早期基线见[首轮测量](OptimizationProgress.md)。

## 版本范围

|阶段|产品源码 SHA-256 前缀|Release 程序 SHA-256 前缀|证据范围|
|---|---|---|---|
|G1|b0a786b8fb39|4a32d6edf02c|客厅单灯、动态切换、画面对照和七组常规计时|
|C5|21b077b2fd2c|199da4726608|刚体矩阵检查集成后的构建、回放与七组常规计时|

这些 SHA-256 对应提交前包含工作树修改的快照。它们的 Git 基点是 `baa3afe5`。各自的完整命令、构建配置和回执摘要由[工作台账](../feature_list.json)记录，不能仅凭 Git 基点把不同版本的证据互换。F1 将这些实现按模块提交，另做常量命名、头文件顺序、JobGraph 行尾和文档整理。此前的构建与速度结论只适用于表内版本。F1 另以 Release 和 Debug 各 201 项定向测试复核帧等待、DX12 状态分类、场景历史及 GI 回读。

## 验收与决策

- C5 在 Windows x64、RTX 4070 Ti 上的[架构](../.agent-harness/receipts/Architecture.57ddc72dfaca4e9d8a16479a965a2b16.json)、[Release](../.agent-harness/receipts/BuildTruth.ce263f54f7c54315ab2b750c8cabf89d.json)、[Debug](../.agent-harness/receipts/BuildTruth.f0c31ca40274480c8d90b04b98890643.json)、[硬件光追](../.agent-harness/receipts/RequiredSuite.92440cabadbe46088ccbb983526e6575.json)和 [Shipping](../.agent-harness/receipts/RequiredSuite.da6bf02fd57e4d64968154081841a57c.json) 均有独立回执。Shipping 验证的是 Low 档的短程运行。默认着色器对比覆盖 DX12、Vulkan 各 139 个程序，画面重放为 63 对 DX12 和 1 对重烘参考的 Vulkan。
- C5 在 x64 上分列检查矩阵指数位，保留标量回退。独立 Release 对照中，刚体常量准备平均从 0.533 ms 降到 0.196 ms。相同负载的串行和提前准备各 4 对，逐轮 P95 均值分别降低 5.39% 和 3.21%。耗时取自隔离程序，不能与另一时间段的整机运行直接相减归因。
- 正式 C5 性能组采用 DX12、Deferred、Direct、Realtime High、原生 2560 × 1440。Bistro 两组提前准备与一组串行各测 4 轮，每轮 560 帧。Bistro、客厅、车站和峡谷固定机位各 4 轮，每轮 300 帧。完整 28 轮均达平均 ≥60 FPS 且 P95 ≤16.67 ms 的目标，11,520 帧中仍有 46 帧超出 16.67 ms。两次未完成的运行保留失败状态，不能计作通过。
- 生产路径保留 Direct、Auto、现有队列策略和 TAA。单灯参考和 SSR 空窗口早退只能显式选择独立烘焙，使用方法见[场景工具说明](../Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md)。动态切灯、临时清除显示历史、替换岩体索引、改排序及计时插桩均未进入默认程序。没有启用场景探针缓存或虚拟几何流送。
- Vulkan 对已提交工作等待可靠完成或明确设备丢失，再释放相应所有者。重复等待错误可能延长终止排空。受控注入不能证明物理掉卡恢复。未对其他平台作同等硬件承诺。

## Bistro 两次未呈现

|C5 运行标识|轮次|目标帧|最后呈现|退出前的实际状态|
|---|---:|---:|---:|---|
|`g1-c5-eval-serial`|3|627|625|已应用并提交，最后未呈现序号为 627|
|`g1-c5-eval-repeat`|1|2107|2106|已应用并提交，渲染与原生表面均为第 1 代、2560 × 1440|

两次均为 `waitCode=6`（`TargetPresentationSkipped`），邮箱替换计数为 0。进程退出码为 1，启动脚本没有超时。两个失败轮次都没有生成完整的帧序列。首个串行批次的第 2 轮另有 52.33 FPS、P95 24.07 ms 的预算失败。原配方重测的 `serial2` 与 `repeat2` 各自跑完四轮，未与中断批次拼接。

[DX12SwapChain::Present](../Source/Runtime/RHI_DX12/Private/DX12SwapChain.cpp#L178) 将 `S_OK` 归为呈现成功，`DXGI_STATUS_OCCLUDED` 归为未呈现，设备移除和其他错误走各自的故障路径。两次原始日志没有对应的 RHI 错误，遮挡符合该分支，但缺少原始 HRESULT 和窗口状态，无法据此确认遮挡、最小化或驱动故障。G1 早先一次测得的 0×0 窗口属于独立事件。

[渲染线程](../Source/Runtime/Render/Private/Runtime/RenderThreadRuntime.cpp#L2033) 分别记录提交与呈现，只有已确认的修订能推进变更日志的回收。[精确等待](../Samples/Common/Private/RuntimeFrameDriver.cpp#L317) 必须在目标未呈现时返回失败。不要跳过该帧或用后续帧的结果填补。复发时应按源序号保存首次非成功的 HRESULT、同步间隔、Present 标志、窗口可见性、尺寸和表面代次，再判断原因。

## 客厅约半秒长帧

|G1 轮次 / Tick|源帧|相邻 Present 返回间隔|本帧 CPU 处理|其中 Present 调用|GPU 终端区间|相邻 GPU 终端区间间隙|
|---|---:|---:|---:|---:|---:|---:|
|2 / 97|123|498.6887 ms|4.6585 ms|0.1600 ms|4.5896 ms|492.4078 ms|
|3 / 119|144|449.1879 ms|3.5039 ms|0.1337 ms|4.0141 ms|442.2308 ms|

两帧的前后帧都在 3.1–4.7 ms 附近，GPU 完成值连续。根据[呈现时钟的采样位置](../Source/Runtime/Render/Private/RenderSubsystem.cpp#L381)，从返回间隔扣除本帧 CPU 处理总时长后，分别至少有约 494.03 ms 和 445.68 ms 落在本帧处理开始之前。CPU 与 GPU 有重叠，不能相加。现有数据无法说明系统在这些区间内完全空闲。

此次常规运行没有开启宿主分段计时。后续若复发，先以同一配方单独启用 `-TraceSetup`，核对消息泵、应用更新、帧发布、渲染线程唤醒与帧取得。需要操作系统调度记录才能判断线程是否被长时间挂起。C5 客厅四轮最大值 7.44 ms，仅说明这次未复现，尚不能认定问题已修复。

## Standards

以仓库规则审查，清理了交接中重复的过期指令，修正局部常量命名与头文件排序。分支比较将改动后的 JobGraph.cpp 识别为新增文件，因此一并规范剩余 78 行 CRLF 和 3 个空行的尾随空格。另有 1 项维护建议。[绘制计划校验](../Source/Runtime/Render/Private/Renderer/RenderDrawPlan.cpp#L548) 的重投影路径单列静态字段，扩充条目时应同步检查两条路径，保留浮点深度位模式的比较。此处未改动行为。

## Spec

对照总方案、接口与回归，未发现阻断本次分支推送的确定性规格回归。两类现场异常仍缺少直接归因证据。全量重置后不返回逐对象 ID 的行为在原基点已存在，当前只省略不会被读取的全量日志列表。

## 证据索引

原机的 `build/RenderAcceptance1220/` 包含 `G1-acceptance.json`、`C5-acceptance.json`、`g1-c5-eval-7-performance.json`、`g1-present-gaps.json` 和 `c5_report.json`。Bistro 原始错误见 `build/win_x64_release/ShowcasePerformance/` 下相应运行的 `bistro-showcase-pair-3-dx12/stdout.log` 第 976 行和 `bistro-showcase-pair-1-dx12/stdout.log` 第 5770 行。大体积采集数据、模型副本和离线打包产物保留在本机，仓库只收录源码、测试、说明和台账实际引用的不可变回执。
