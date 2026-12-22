# RenderVerseX 渲染框架专项审核

[渲染优化清单与分版基线](RenderingOptimizationChecklist.md) · [分效果评估](RenderingEffects.html) · [交互版与时序回放](ArchitectureReport.html#rendering) · [复跑资料](ArchitectureReport.html#evidence) · [全引擎总览](README.md)　|　2026-12-19 · 只读分析与方案设计

**首要决策是把“已应用、已提交、已呈现、GPU 已完成”分别交给真正观察到结果的模块。** 当前实现的主干已经按这四个事实分工，异常分支还有混用。独立 CPU 探针复现了两条跨模块错误时序。它们比拆 SceneRenderer、重写 RenderGraph 或切换默认 GPU Driven 更应先处理。

|次序|专题|证据强度与适用范围|建议|
|---|---|---|---|
|1 · P0|[F1 呈现回执与变更日志](#f1)|真实 Runtime、Database 和 RenderScene，受控未呈现结果|按已提交的呈现回执回收变更记录，保留提交进度。|
|2 · P0|[F2 Resize 与帧代际](#f2)|真实 dedicated executor，三次强制交错。观察到交付错配，未观察原生画面。|定义旧代、当前代、未来代处理，联合选择控制消息与待消费帧。|
|并行验证 · P0 候选|[F3 Vulkan 部分提交失败](#f3)|真实分支摘录与状态模型。未做 Vulkan 故障注入。|先补非设备丢失的失败证明，再决定是否改变 RHI 接口。|
|性能第一步 · P1|[F4 控制运行偏差](#f4)|2K 历史原始序列，逐 Tick 核对工作量，另有带跟踪样本。|同程序重复测量和调度分层，避免把环境差异算成算法收益。|
|优化试点 · P1|[F5 计划与诊断](#f5)|实际图代码的合成 CPU 分配计数。尚未证明整帧收益。|同一帧先去掉重复诊断构造，保持计划和访问结果可逐项比对。|
|优化候选 · P1|[F6 Direct 与绘制准备](#f6)|调用链和独立计时，包含父子阶段。|按真实惰性条件减少刚体常量更新和不可变字段复制。|
|演进 · P2|[F7 功能组合与生命周期](#f7)|水面双份逻辑和 GI 跨阶段接线已逐文件核对。|先收敛窄输入，再按真实消费者决定是否独立 GI Feature。|

首轮 R01–R18 是全引擎清单。F1–F7 是渲染专项的决策顺序，F4–F6 细化 R13，F7 与 R18 相关。两套编号不直接相加。下文 `R/` 指 `Source/Runtime/Render/Private/`，`V/` 指 `Source/Runtime/RHI_Vulkan/Private/`。

## 1　架构全景与所有权

```text
更新线程    FrozenSceneSnapshot → EcsFrameExtractor → EcsRenderFramePipeline
                                  ├─ 有序 SceneUpdate(revision) ────┐
                                  └─ 最新 Frame(sequence, required) ├─→ RenderThreadRuntime
平台线程    Surface(generation) ────── 控制邮箱 ──────────────────────┘
渲染线程    RenderSceneDatabase → RenderScene::ApplyFrameV5
                   ↑            → SceneDrawPreparation → FramePolicyCompiler
                变更记录          → SceneRenderer → DefaultRenderComposition
                   │                               ├─ FeatureRegistry / Blackboard
                   │                               └─ Pass 声明、共享附件、执行回执
                   │            → RenderGraphCompiler → Executor → RenderContext
                   │                                              ├─ 队列提交 → 访问状态
                   └─ 场景呈现凭证 ← 合格呈现 ← Present ──────────────┤
设备队列                                                          └─ GPU 完成 → 帧槽与租约
```

|决策|现在由谁做|调用者必须知道的条件|
|---|---|---|
|新状态可否发布|`Engine/Private/ECS/EcsRenderRuntimeComposition.cpp:256–338`、`EcsRenderFramePipeline.cpp:134–281`|尝试号可跳过。场景更新已接收但帧未接收也是合法结果。不能按帧号补造场景进度。|
|哪个包可以消费|`R/Runtime/RenderThreadRuntime.cpp:750–813,1615–1715,1783–1804,1934–1938`|场景更新 FIFO 不可任意跳过，视图邮箱允许覆盖。数据库修订只需达到 required 的下限，表面代际涉及精确身份。|
|CPU 场景怎样复用|`R/Renderer/RenderScene.cpp:623–800`、`SceneDrawPreparation.cpp:575–650`|检查实际数据库、资源内容版本、相机身份、时序及精确句柄。对象表、可见列表和上一帧历史有不同失效条件。|
|采用什么绘制路径|`R/Renderer/FramePolicyCompiler.cpp:103–138,821–870`、`R/Policy/RenderPolicyResolver.cpp:355–393,686–777`|配方、逐 pass 的绘制提交方式、GPU 队列拓扑、CPU 并行录制是四个独立决定。|
|谁能把 Pass 插入图|`R/Renderer/SceneRenderer.cpp:7389,8651–8699`、`R/Features/DefaultRenderComposition.cpp:283–365`、`RenderFeatureRegistry.cpp:1329`|Registry 约束生产者、阶段和来源。Blackboard 校验图、录制代际、帧、视图、record epoch。后绑定 HDR 附件必须保持来源可追溯。|
|谁决定物理资源与队列|`R/Graph/RenderGraphCompiler.cpp:1908–2020,2198–2285`、`RenderGraphExecutor.cpp:1257–1344,1539–1559`|先做裁剪、依赖、寿命与 barrier 规划，再在 Executor 实例化。计划一次性消费。所有后端对象创建走设备接口。|
|什么时候能丢弃|`R/Context/RenderContext.cpp:531–635,944–977`、`R/Renderer/SceneRenderer.cpp:3292–3314,3668–3677,4017–4022,4118–4190`|精确提交点确认访问状态，未提交可回滚。合格呈现后写时间历史。设备工作结束后释放跨帧资源。窗口代际切换还要处理原生 Present 的持有。|

**模块深度判断。** 保留 RenderSceneDatabase、RenderGraph 和帧槽完成令牌。删除其中任何一个都会让每个消费者重新处理修订连续性、资源访问或设备寿命。可以删掉的复杂度是两次推算同一结果、完整诊断对象作为调度输入，以及多个配方各自重建同一份输入。`SceneRenderer` 仍适合持有全帧协调责任。把私有函数平移到更多文件，不会减少调用方必须知道的状态。

<a id="f1"></a>
## 2　F1 · 未呈现的提交提前消耗场景变更

**触发顺序。** 场景修订 1 已经呈现。修订 2 的 sky 修改成功应用并提交，交换链没有接受呈现。随后再交一张需要修订 2 的视图，再提交修订 3 的增量，最后送一次修订 4 的全量重置。

|序号|数据库修订|受控结果|transport 已提交 / 已呈现|新候选能否提交|
|---:|---:|---|---|---|
|1|1|成功|1 / 1|能，0 → 1|
|2|2|已提交，未呈现|2 / 1|当帧有候选，但不应确认|
|3|2|仅视图重试，消费成功|3 / 3|不能，缺从 1 到 2 的日志|
|4|3|增量消费成功|4 / 4|不能，缺从 1 开始的连续范围|
|5|4|FullReset 成功|5 / 5|能，1 → 4|

`scene_watermark.cpp` 使用真实 `RenderThreadRuntime`、`RenderSceneDatabase`、`RenderScene::ApplyFrameV5` 与 `CommitPendingPresentedSceneReceipt`。内联执行器和自定义 consumer 提供是否呈现的结果。两个对照均成功，分别为修订 2 正常呈现、未呈现的那一帧没有新场景变更。**丢失的是下一份凭证所需的变更范围，内部最后确认的修订仍为 1。** 从正式实现可推断，未呈现当帧保留先前的呈现证据，随后成功呈现若候选无效，诊断里的 presentedScene 会被清空。探针没有实现诊断发布或读取产品 JSON，也没有复现 GPU 画面错误。

**证据链**

- [RenderThreadRuntime.cpp:1992–2012](../Source/Runtime/Render/Private/Runtime/RenderThreadRuntime.cpp#L1992) 的 `frameConsumed || frameResult.submissionNotPresented` 同时推进提交进度、调用 `AcknowledgeChangesThrough(appliedSceneRevision)`。其中 Running 只描述运行状态，接口注释允许 Running 且未呈现。
- [RenderSceneDatabase.cpp:1720–1804](../Source/Runtime/Render/Private/Renderer/RenderSceneDatabase.cpp#L1720) 删除所有不高于该修订的日志。`CollectChangesSince` 需要连续范围或重置。
- [RenderScene.cpp:679–688](../Source/Runtime/Render/Private/Renderer/RenderScene.cpp#L679) 从上次提交的呈现凭证基线取变更。`:1566–1572,1598–1617` 遇不连续范围会清空候选。`R/Renderer/SceneRendererEvidence.cpp:245–264` 明确拒绝将不完整候选标为可用。
- [SceneDrawPreparation.cpp:579–603](../Source/Runtime/Render/Private/Renderer/SceneDrawPreparation.cpp#L579) 将凭证结构有效作为复用前提。这使后续视图可能走 `View.Rebuild.Source`，是需要计数的性能后果。没有据此将 Bistro 的帧时间波动归因于这个问题。
- `Tests/RenderSceneValidation/main.cpp:2350–2439` 直接使用 renderer，保留了日志。`Tests/RenderThreadRuntimeValidation/main.cpp:1495–1601` 由测试 consumer 注入证据。两侧单独通过仍能漏掉组合问题。ECS 的精确移除证明另有进度，当前证据不支持实体被错误释放的结论。

**建议 A**　把变更记录的回收依据改为已成功确认的 `databaseInstanceId + appliedSceneRevision`。仍及时推进 applied 和 submitted，不能以 required 修订代替实际应用值。只有确认存在、同数据库、单调且不越过当前值，才允许删除。短期实现局部，长时间遮挡时必须限制增长。保留最大未确认条数、字节和年龄，超过上限要求有控制的重置或背压。

**替代 B**　在 RenderScene 维护待呈现范围，按现有算法保留有序摘要与合并后的变更身份。可减轻长期未呈现的日志压力，但摘要以起点和终点初始化，任意拼接哈希会改变证据。多一份状态及失败恢复测试。先采用 A 做正确性基线，再决定是否需要 B。

**验收**　将上表和两个对照变成组合回归。补充连续多次未呈现、首次呈现失败、新数据库与 lagging required。确认后同修订再次呈现应为空增量，不能重复计入 sky。验证失败时停止推进回收。测试应断言内容、范围、摘要和序号，而不只断言最后呈现序号。

<a id="f2"></a>
## 3　F2 · 控制消息和新帧的读取可以交错

真实 dedicated executor 上用 `IRenderFrameAcquireHook::BeforeFrameAcquire` 固定交错。消费者控制的是当前 HAL surface 编号，不创建原生窗口。三次得到相同输出。

```text
seq=1 packet=1 active=1 db=1
seq=2 packet=2 active=1 db=1
apply surface=2
seq=3 packet=2 active=2 db=1
seq=4 packet=1 active=2 db=1
```

单个生产者先提交 resize G2，再发布需要同一数据库修订的 G2 视图。Render pump 已经取完控制消息但还没有取帧，因而先消费 G2 包，再应用 resize。第四帧则单独验证旧代高序包。`R/Runtime/RenderThreadRuntime.cpp:908–912,1615–1623,1703–1715,1783–1804,1934–1938` 的截止序号只淘汰请求前已经发布的包。`R/RenderSubsystem.cpp:268–271,359–377` 的注释要求等待本代包，实际提交使用 context 的 surface。`Tests/RenderThreadRuntimeValidation/main.cpp:462,4915–4941` 还保留用 G1 包在 G3 下呈现的用例。修订兼容规则前不能把它悄悄改成另一个含义。

**建议 A**　保持场景 FIFO 独立，在实际消费之前做代际判定。旧代丢弃且记录原因。同代同时核对有效尺寸。已获准、尚未应用的未来代保留一个最新包，先处理控制消息。有更新代替换时再判旧代。未知未来代明确拒绝，不能无限等待。代价是少量比较和一个有界等待位置，要明确旧包捕获如何失败。

**替代 B**　同一个发布临界区原子地取 controls 和 frame，锁外处理 resize 和 GPU 工作。能关闭本轮中间窗口，仍不能替代对迟到旧包的身份判定。锁竞争和原有资格请求绑定顺序都要重新验证。

**验收**　复用现有 hook，覆盖 G1→G2、G2 被 G3 合并、窗口暂停恢复、只有视图更新及带场景更新。不能丢可靠增量或跨代兑现捕获。先验证 transport，再用 DX12 / Vulkan resize 实测。现有帧槽栅栏和 `WaitForSurfaceGeneration` 保护设备寿命，无法代替这一步。

<a id="f3"></a>
## 4　F3 · Vulkan 队列计划失败后，谁还拥有已提交前缀

[提交分支](../Source/Runtime/RHI_Vulkan/Private/VulkanCommandContext.cpp#L3590) 先调用 `ReportRuntimeFailure`，再用 `submittedAnyBatch && status == Ready` 决定是否等待。`V/VulkanDevice.cpp:1828–1875` 的首次普通错误会同步发布 FatalError。`vk_fault.py` 摘取实际分类、状态存储、读取及失败分支，用计数器代替驱动和销毁操作。模拟前批成功、后批 OOM 得到 `status=FatalError waits=0 destroyBranch=1 returnedZero=1`。**这里只证明分支顺序。前缀是注入条件，进入销毁分支不等于已观察真实对象提前释放。**

- `V/VulkanDevice.cpp:1034–1036,1640–1673` 允许独立队列。`V/VulkanCommandContext.cpp:3386–3413,3433–3464` 仅在跨实际 VkQueue 的依赖上创建 timeline semaphore。共享队列时没有这种跨队列信号风险。
- `R/Context/RenderContext.cpp:554–567,620–635` 收不到有效终端点就清 pending contexts，并在设备非 Ready 时走 MarkDeviceLost。`V/VulkanCommandContext.cpp:655–662` 的析构释放命令缓冲。即使没有跨队列信号，也要核对已发出的命令。`R/RenderSubsystem.cpp:2224–2240` 将终止状态映射到上层结果。
- **方案 A**　在 Vulkan 内部区分无本次提交、部分已提交、真实 DeviceLost。普通错误先保留所有者，再取得明确的排空结果。`:3344` 已持队列互斥，直接调用 `VulkanDevice::WaitIdle` 会遇到 Ready 门槛和重复加锁。仅当返回前排空成功或已确认设备丢失时，才能把处理完全留在 Vulkan 内部。再次失败且无法确认 loss 时，RenderContext 与宿主也必须保留在途上下文、图租约及旧帧所有权并保留首个故障。RHI 计划只借用上下文，单独保住后端信号量不足以保证安全。正常路径无需额外等待。首批即失败也要考虑旧帧。
- **方案 B**　让 RHI 的提交结果携带已接受前缀和可用完成点，RenderContext 统一接管未决批次。可以跨后端表达部分成功，代价是 RHI 公共接口、所有实现及测试要一起迁移。先用 A 验证问题，第二个后端出现同样需求再扩。
- **必须补的证据**　在 `Tests/VulkanValidation/main.cpp:4204,4406` 对照独立及别名队列，注入首批失败、后批失败、排空再次失败和真实 loss。记录成功提交、等待结果、最后引用释放和对象销毁顺序。未跑此原生矩阵，不把风险记成驱动崩溃。

<a id="f4"></a>
## 5　F4 · Bistro 漫游为什么不能只看一组数字

在 `build/win_x64_release/ShowcasePerformance/tourcpu-*` 追加复算 20 个普通测量进程和 5 个独立跟踪进程。合计 7,500 个间隔，和首轮报告的 6,000 个旧间隔分开。普通组均为 RTX 4070 Ti、DX12、2560×1440、Realtime、Deferred、Direct。每轮舍弃 60 个预热 Tick，取 61–360，按 Present 返回间隔求均值的倒数和 nearest-rank P95。每轮同时满足平均 ≥60 FPS 和 P95 ≤16.67 ms 才算达标。以下是磁盘上的既有测量，部分记录与其他本机构建或审查活动处于同一时段，不视为隔离机器的因果实验。

|组别（目录去掉 tourcpu-）|程序前缀|合并 FPS / P95 ms|四轮 P95 ms|达标|
|---|---|---:|---|---:|
|i-tour-bench · 提前准备|BBBF54C079E5|72.94 / 14.824|14.401、14.932、15.037、14.682|4/4|
|i-confirm-bench · 同模式复测|BBBF54C079E5|47.69 / 26.223|27.107、15.712、25.095、27.110|1/4|
|j-tour-bench · 提前准备|ACF274815AA9|68.27 / 18.158|19.537、18.158、16.759、17.247|0/4|
|j-confirm-bench · 提前准备复测|ACF274815AA9|73.63 / 14.855|14.932、14.855、14.857、14.532|4/4|
|j-serial-bench · 串行|ACF274815AA9|60.34 / 19.222|21.208、18.145、17.909、20.267|0/4|

J 的提前准备和同程序复测也完成了逐 Tick 工作量与提交字段核对，4 轮复测的差异数均为零。I 的两组 summary 中，可执行文件、场景、相机、驱动、shader 清单、资源目录信息、呈现时钟及实例化选项相同。对照首轮，8×300 帧的 `work` 和 `submission` 字典在相同 Tick 上逐一相等。每个原始文件通过 summary 中的 SHA-256。结果如下，单位为毫秒。分段有包含关系，不可直接相加。

|数据|接受帧 CPU|应用|可见性|策略|图构建|图编译|实现与录制|GPU 终端跨度|
|---|---:|---:|---:|---:|---:|---:|---:|---:|
|I 首组|13.197|1.642|1.425|0.751|4.089|0.381|4.289|7.410|
|I 确认|20.202|2.414|2.119|1.136|6.205|0.592|6.752|7.752|
|J 提前准备|14.100|1.789|1.566|0.784|4.515|0.386|4.500|7.344|
|J 提前准备复测|13.072|1.647|1.436|0.744|4.066|0.377|4.235|7.099|
|J 串行|13.261|1.555|1.330|0.731|4.255|0.381|4.296|7.002|

**第一条判断。** I 的确认组多个 CPU 阶段同时增长，接受帧 CPU 均值增加 7.005 ms，GPU 终端跨度增加 0.342 ms。现有数据优先支持调查 CPU 执行环境、串行准备和等待。不能据此锁定某个 shader、单个 pass 或某项线程策略。

**第二条判断。** I 的另外四次 normal 跟踪使用同一程序、相同逐帧工作量。按每帧全部采样点出现的 `efficiencyClass` 分组，再对同一个 Tick 比较。没有把跨类迁移的帧塞进单一类别。

|采样点所见类别|间隔数|CPU 接受帧均值 ms|GPU 终端均值 ms|
|---|---:|---:|---:|
|均为 0|644|23.961|7.974|
|均为 1|516|13.850|7.388|
|同时出现 0 和 1|40|17.345|7.408|

剔除混合类，297 个 Tick 同时有两类观察。先在每个 Tick 内按类别平均，再给各 Tick 相同权重，得到 **23.943 对 13.882 ms**。297 个 Tick 都是类别 0 较慢。它们来自四个进程，不能当作 297 次独立随机化试验。采样点不能证明帧内从未迁移，普通测量组没有这些点，也不能倒推确认组一定跑在某一类上。`Samples/Common/Private/SampleRunner.cpp:6673–6695`、`R/RenderSubsystem.cpp:60–108` 和 `R/Runtime/RenderThreadPlatform.cpp:66–133` 已有条件性的 Windows 性能核偏好，明确的进程设置和不支持的平台会限制它。不要重复加一层绑核。

**第三条判断。** J 首组提前准备的平均吞吐高于串行，接受帧 CPU 并没有变短。重叠能把一部分主线程等待藏在渲染期间，不能代替减少帧内工作。J 第一组四轮 P95 都超预算，同程序同模式复测又四轮全部通过。后一组是有效的局部通过记录，无法消除跨组波动。只在相同可执行文件、相同视图和实际调度记录下，按 AB/BA 顺序交错重跑，分开普通性能和 trace。保持其他编译、捕获及进程负载相同，再比较每轮 P95。

### 从 J 的单独跟踪选取实验

`tourcpu-j-motion` 有 300 个带事件的帧，不参与资格结论。每个阶段先累加同名事件，再除以 300。Renderer 统计是 CPU 区间，GPU 真实 pass 耗时需要另测。

|阶段|均值 ms|如何使用|
|---|---:|---|
|BuildRenderGraph|4.527|父区间。FeatureRegistration 3.300，AddFeaturePasses 2.929，后者内含各 Feature。|
|DeferredGeometry / Translucency|1.824 / 0.835|是注册阶段的功能级 CPU 时间。不能解释为延迟或透明 shader 在 GPU 上的时间。|
|ShadowPass 注册 / 录制|1.037 / 0.350|共享 caster bindings 在注册阶段有 0.646。需按阶段拆分。|
|GBufferPass 注册 / 录制|0.320 / 2.428|录制的 Bindings 0.798 包含 RigidConstants 0.544。DrawCommands 另有 0.523。|
|View.Rebuild.Camera / View.DrawPlan|1.509 / 0.549|相机变化后仍需重算依赖深度和顺序的内容。|
|Policy.TryReissueDirectPlan|0.583|已有重发仍做逐项确认。只缩减被反复证明的不变量。|
|Setup.JoinRasterCopies|0.747|等待时间取决于并发工作，不能把它全部算成内存拷贝时间。|

在 AddFeaturePasses 区间内，线程本地 recorder 平均每帧登记约 1.07 次 buffer、27.05 次 descriptor set 和 1 次 sampler 创建。对应调用区间约 0.047、0.083、0.004 ms。这不包含其他线程、驱动延后工作和普通容器分配。只凭这些条目难以解释整个注册阶段，下一步应单列数据投影、回调捕获、资源准备和同步。

<a id="f5"></a>
## 6　F5 · RenderGraph 提交计划与诊断耦合

### 拆开看一次成功帧

1. `R/Graph/RenderGraphExecutor.cpp:1257–1273` 在 MultiQueue 录制时构造计划。`RenderGraph.cpp:1020–1026` 先为**全部** pass 构造诊断，包含已裁剪项。`:359–412` 拷贝名字、语义错误、正反邻接和用法。调度核心 `:416–455,604–633` 实际读执行顺序、裁剪状态、计划队列和前置依赖，初始导入资源的 release 批次另行补入。
2. `SceneRenderer.cpp:6960–6964 → 1676–1679` 在录制后构建工具快照。`RenderGraph.cpp:2898–2903` 再次构造详细 pass 信息和计划。
3. `RenderSubsystem.cpp:1960` 确认提交后，`SceneRenderer.cpp:3677 → 1683–1696` 重算帧诊断。没有开始另一帧，已构建图仍会经过上述完整路径。合格的质量采样还可能单独读取图。GraphicsOnly 不涉及第 1 步的多队列录制，但成功帧仍有后两次刷新。
4. `SceneRenderer.cpp:6239–6243` 已经结束 graphRealizeRecord 计时。录制后与提交后的刷新不能直接塞进 graphCompile 或 graphRecord 做归因。应对两个刷新点分别测量。

### 用合成图隔离分配

`graph_cost.cpp` 直接编入现行 RenderGraph.cpp 和 RenderGraphCompiler.cpp。CPU 合成纯 Graphics 图，独立纹理、每个 pass 写一个目标，仅导出存活目标。预热后测三遍，均得到相同结果。表中是调用局部、同线程、普通全局 `new/new[]` 的**申请次数 / 字节数**。不代表峰值显存、实际场景分配或耗时。

|保留 / 裁剪|名称|GetSubmissionPlan|GetDiagnostics|已有诊断作为输入，仅运行批次计算|
|---|---|---:|---:|---:|
|16 / 0|短|29 / 4,692|32 / 7,508|12 / 468|
|16 / 48|短|77 / 17,835|80 / 28,946|12 / 900|
|16 / 112|短|141 / 35,307|144 / 57,426|12 / 1,476|
|16 / 112|长|269 / 39,403|272 / 61,522|12 / 1,476|
|64 / 0|短|81 / 18,743|84 / 30,046|16 / 1,808|

即使有效批次一直只有一个、执行 pass 一直为 16，计划读取成本也随裁剪项和名字增长。控制列复用已经产生的诊断，省略初始队列 release，该图不含导入资源。它帮助定位复制来源，不能用差额预测产品收益。没有在探针中执行 MultiQueue 或 GPU。

**建议 A，优先验证同帧复用。** 计划读取紧凑的不可变输入，另向工具导出详细视图。以 graph identity、recording generation、plan hash 和实际拓扑限定同帧生命周期。排队和工具共用一个有序批次结果。录制后冻结静态信息，提交后只更新真正变化的完成、租约、错误与回执字段。先保存旧输出作为对照，逐项核对 pass 顺序、阶段、同步原因、终端 join、导入 release、诊断 JSON。风险是漏投影提交后变化的计数。内部缓存增加少量帧槽驻留，避免改公共 ABI。

**替代 B，保持现有接口，仅按需生成详细工具快照。** 代码范围可能更小，但有消费者要求读取最近完整帧，不能在图已销毁后回调读取。必须保证异步读者得到同一帧不可变副本。若所有普通宿主都持续读取完整快照，B 的收益会很小。先核 `Tests/RenderPassValidation/main.cpp:32082` 等消费者。

**暂缓跨帧可执行图缓存。** J 普通组编译均值仅 0.386 ms。图构建均值 4.515 ms，包含注册、准备和等待。只有编译缓存，即使假设编译区间全消失，也不会自动消掉这些构图工作。`RenderGraphExecutor.cpp:1539–1559` 校验一次性身份。导入状态、回调捕获、历史附件、访问范围和 transient lease 不能直接跨帧复用。物理队列不同的只读访问也可能需要所有权移交。

<a id="f6"></a>
## 7　F6 · 绘制路径已经有复用，下一步缩小每帧变化的数据

`R/Renderer/SceneDrawPreparation.cpp:575–650,907–976,1132–1164` 已区分静态复用、相机变化和真正的场景重建。`RenderDrawPlan.cpp:660–698,739–768` 在相机重投影时复制 prior entries，更新可见性、深度和哈希，维护独立的验证数据。`FramePolicyCompiler.cpp:300–342,821–870` 仍核对来源、序列和实例分组。相机改变时无需重新创建所有几何内容，现行代码已经实现了这部分。

|方向|可落地试验|成本、反例和停止条件|
|---|---|---|
|A · 减少计划副本|基于不可变 packet source 共享身份、稳定顺序与分类。每帧单独保存深度、可见位、当前序号和变化的分区证明。仍在构造时验版本。|潜在减少拷贝和带宽，多一层索引可能伤局部性，旧包持有时间变长。透明先后、同深度、资源换代、相机切换、裁剪边缘、抖动都需对照。|
|B · 只缩小刚体 GBuffer 常量的失效条件|`R/Passes/OpaquePass.cpp:1069–1090` 要求 previous projection 字节相等。`R/Pipelines/ObjectConstantBindings.cpp:392–445` 为刚体重算和上传。先按实际 shader permutation 反射确认，再实验保留同布局的 GBuffer 专用页。|`Shaders/DefaultLit.hlsl:74` 与 `DepthOnly.hlsl:47` 中旧 WVP 只见声明，`ObjectVelocity.hlsl:121` 确实读取。禁止全局删除。蒙皮、风、velocity、历史重置和在飞页必须独立。会增加页预算与失效键。|

优先做 A 的计数与小范围对照。B 只有在实际 shader ABI 审核通过后才值得试。两种方案均应分别记录生成字节、CPU 时间、GPU 时间及峰值驻留。测量不足则保留原行为。

**GPU Driven 的约束。** `FramePolicyCompiler.cpp:103–138` 的 workloadBeneficial 当前仅表示候选数非零，不能解释成已证明快于 Direct。`RenderPolicyResolver.cpp:686–777` 仍核对后端资格和 pass readiness。IndirectGrouped 组由 CPU 准备，GPUResidentScene 要求匹配的持久镜像与绑定。`GPUDrivenFrameOwner.cpp:870–873` 的该剔除输入把 compute execution domain 设到 graphics。`GPUCulling.cpp:365–369,5594` 与可见性记录不能支持对象 Hi-Z 已启用的结论。

`build/win_x64_release/DrawSubmission/real-bistro-route-perf-02/summary.json` 是 F6FAD320B40F 的旧配对。捕获 Tick 24 的像素摘要相等只覆盖该样本。`OpaquePass.cpp:5645–5681` 还有混合路径、组内逆序和交错等表示限制。保留 Direct 参照，不以更少 draw call 或另一程序的平均帧率切换默认路径。

<a id="f7"></a>
## 8　F7 · 什么时候增加 Pass，什么时候增加 Feature

**判断标准**　仅在现有阶段内增加一段 GPU 工作、生产和消费范围都局部时，用现有 pass。需要跨阶段对外提供稳定语义、由另一功能依赖、拥有独立历史或存在替代实现时，才评估独立 Feature。现有两个 renderer 检查器都通过，建议沿已有 Composition 所有权演进。

### 水面是局部输入收敛的合适试点

```text
当前   Forward  ─→ 构造水面输入 ─┐
       Deferred ─→ 构造水面输入 ─┴→ WaterFeaturePass

建议   两个配方各保留自己的插入位置
       当前阶段的 HDR / 深度 / 曝光 / 视图身份
          → 同一份输入校验与投影 → WaterGraphPassData → WaterFeaturePass
```

`LegacyForwardFeatureAdapter.cpp:63` 和 `DeferredRecipeFeatureAdapter.cpp:68` 两个 `BuildWaterSurfaceRecordInput` 函数体逐行去首尾空白后，仅查找 WaterFeaturePass 时 `&bundle` 与 `bundle` 一行不同。共享输入检查有两个真实调用者。`DefaultRenderPassBundle.cpp:226`、`WaterFeaturePass.cpp:1300` 已有局部数据载体。保留精确 HDR mip 链、匹配曝光和同视口 D32 深度的校验。不要把共享深度生产移进水面，关水时薄片透射与粒子仍会消费，见 `Tests/RenderFeatureValidation/main.cpp:3299,3430`。

最小方案在既有组合实现内共用投影，避免新公共头，预计运行与内存近似中性。替代方案把水面提高为独立节点，会增加配方排序、禁用路径和回执适配成本。目前没有证明这些成本能换来足够收益。

### GI 更适合验证真正的跨阶段所有权

`R/Features/ReflectionFeatureAdapter.cpp:286–301` 先让 GI 生成新 HDR，再传给 reflection。`PostProcessPipelineFeatureAdapter.cpp:218,565,595,605,650` 参与历史准备、提交和放弃，`SceneRenderer.cpp:3292–3314` 转发准确提交身份。`Source/Runtime/RenderContracts/Include/RenderContracts/RenderFrameValidation.h:357–372` 还约束配方、后处理、velocity 与 TAA。

**保守方案**　保留现行次序，把 GI 专有的提交、历史和放弃集中到同一现有所有者，外层只调用通用生命周期阶段。改动小，但反射仍需要知道 GI。**独立方案**　把 GI 输出定义为反射前的颜色契约。关闭时按相同身份转出输入，开启时验证新 HDR、完成与历史。需要修改 schema、特性顺序和组合测试，会增加公共重编及负例。只有能实际删除三处专项接线或有第二个消费者时再选。

`DefaultRenderComposition.cpp:302–365` 的 11 个 Adapter 取用 `inputs.pass`，包含 7 个直传和 4 个带自有上下文的路径。它说明职责传播面，不能据此声称复制 11 份完整场景。`RenderPassRecordContext.h:2662–2717` 已有共享 const 快照和 late-bound HDR。保持快照所有权，将使用范围缩小到真正消费的字段。

## 9　建议的验证顺序和复跑方法

1. 先把 F1、F2 改写为期望正确行为的组合回归。并行设计 F3 的原生故障矩阵。避免通过放松凭证、移除屏障、强行全局 WaitIdle 或跳过设备测试来通过。
2. 用 F4 的方法固定同程序、同资产与等量工作，再用 F5 同帧计划复用做第一组 CPU A/B。每个变体单独开关。核对 G→C→G、Copy→Compute→Graphics、独立叶汇合、导入所有权及旧帧槽。保留 DX12、Vulkan Native 和现有 Build Truth 要求。
3. 再做 F6 的不可变数据复用。F7 的水面小改可独立验收，GI 独立化需等真实变更需求。原有已通过的资格不能代替新实现的验证。

在 [交互版资料区](ArchitectureReport.html#evidence) 下载 ZIP，解压到仓库外的空目录。使用与首轮相同的本地 MSVC、Windows SDK 与现有 Release 依赖。从仓库根运行，脚本在解压目录生成临时产物。

```powershell
$p = Join-Path $env:TEMP 'rvx-audit-1219'
py -3 -B "$p/render_series.py"
py -3 -B "$p/render_probes.py" scene_watermark surface_order graph_cost vk_fault
py -3 -B Scripts/check_renderer_feature_ownership.py --root .
py -3 -B Scripts/check_renderer_target_closure.py --root . --manifest Docs/module-boundaries.json --module-inventory build/win_x64_release/Architecture/RVXModuleInventory-Release.json
```

当前源码快照以证据包内 `observations/render-source.sha256` 为准。主审直接编入关键 C++ 源码，依赖现有 Release 库。对抗复核核对了探针代码和日志。探针断言用于复现，返回 0 不代表引擎已修复。两个 renderer 结构检查通过。未运行新的原生后端、图像、Shipping 或完整 Build Truth。另一次现有 mock 测试向 Git 忽略的 `RenderVerseX.log` 追加了 8 行，未修改引擎源码、仓库测试、构建配置或任务台账。
