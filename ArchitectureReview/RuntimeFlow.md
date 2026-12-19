# 03　从启动到排空

[总览](README.md) · [现有架构](Architecture.md) · [离线交互图](ArchitectureReport.html#flow) · [问题证据](TechnicalDebt.md)

**一次 Tick 的结束、场景更新已接收、视图已呈现、GPU 工作已完成是不同的时刻。** 诊断问题时先确认在等哪一个时刻，再追踪哪个模块能推进它。下文 `R/` 指 `Source/Runtime/`，`S/` 指 `Samples/Common/Private/`。其余源码文件可按 [模块索引](ModuleReview.md) 定位。

## 1　启动与可见性

```text
开发宿主 → CreateDevelopmentEngineRuntimeDependencies ┐
                                                       ├→ Engine（移动接收依赖）
产品宿主 → CreateShippingEngineRuntimeDependencies ─────┘
    添加 Window / Resource / Input / Render 等宿主选择的子系统
    Engine::Initialize
      ├─ Time → 可选 JobSystem → 注入资源、shader、渲染组合
      ├─ 子系统依赖排序 → InitializeAll → 动画与特效共享所有者
      └─ CreateWorld → 初始化桥与处理器 → 成功后才插入名称表
    样例取得主相机 → 加载请求 → 有界等待 → Ready 与时序重置
```

- `S/SampleRunner.cpp:6633–6801,7053–7119` 选择后端、宿主策略、依赖和相机。这个入口关闭了 Engine 自动启动作业池。`R/Engine/Private/Engine.cpp:110–185,896–980` 中局部依赖顺序和宿主提交顺序分离，渲染依赖窗口与资源。
- `Engine.cpp:511–609` 拒绝缺少全局渲染组合、缺少要求的共享能力、空名称、正在排空或同名不同 features 的 World。`WorldEcsRuntimeComposition.cpp:134–259` 只为已接入的功能注册桥，用作用域撤回失败的处理器。
- 布尔失败可进入回滚，构造异常见 [R07](TechnicalDebt.md#r07)。生命周期撤销要涵盖尚未出现在成功列表中的资源，尤其是全局池。

## 2　帧内顺序、时钟和线程

|执行位置|发生的事|跨越接缝的值和限制|
|---|---|---|
|宿主与更新线程|`SampleRunner.cpp:8330–8394,8672–8674` 准备 delta、输入和 sample 更新。`RuntimeFrameDriver.cpp:45–58` 调用 Tick。|无参 Tick 读取墙钟。显式时间允许脚本路线与确定性捕获。Ready 后重置时钟和历史须和正常实时模式区分。|
|更新线程|`Engine.cpp:324–355` 先派发 deferred 事件，再 Tick 子系统和所有带 ECS 组合的 World，然后尝试活动 World 发布，最后推进销毁并记录时钟。|`TickWithoutRender` 仍走这条链。一次发布失败也会推进模拟时间。不能用 Engine 帧计数反推已呈现帧数。|
|每个 World|`Engine.cpp:710–752` 使用各自固定步累积器，按实际执行步数扣减。`SceneEcsRuntime.cpp:192–211,1010–1042` 在屏障分离命令并按分配序号回放。|World 名称表可稳定遍历。竞争生产者进入锁的顺序并不跨次固定。要支持 replay 需另存外部输入、提交顺序、步数、随机种子和版本。|
|Scene 数据|结构变更 → 固定步/可变步处理器 → 空间索引 → 冻结相机、网格、光照和功能值。|`SceneSpatialIndex.cpp:88–145,198–260` 有静态复用和单变换路径，点与范围查询仍扫描。`FrozenSceneSnapshot.cpp:56–82,129–169,325–339` 复用投影后仍复制值以保持快照独立。|
|发布方|`EcsRenderRuntimeComposition.cpp:256–338` 轮询完成、校验 surface 与 ready，随后分配尝试号。`EcsRenderFramePipeline.cpp:134–281` 执行 bridge、提取、传输、确认。|Render 尚未就绪时没有分配尝试号。资源解析失败可能已经用掉序号。只更新场景而未接受帧有明确处理，frame-only 不能伪造场景接收。|
|渲染线程|`RenderThreadRuntime.cpp:750–813,1665–1714` 处理有序更新，维护 RenderSceneDatabase，再获取满足 requiredSceneRevision 的视图。|更新有背压，视图 mailbox 可替换。被替换、提交、呈现、失败是不同诊断。|
|提交与 GPU|应用视图、准备绘制、构建和编译图，录制批次，提交队列，呈现及回收。|`RenderContext.cpp:311–313,531–581,944`。切换窗口代际还要考虑 native Present 持有的图像。没有统一呈现完成令牌时保守等待。|

### 事件与任务怎样穿过一帧

`R/RuntimeServices/Private/Window/WindowSubsystem.cpp:13–51` 经 HAL 建窗、轮询，输入在 `RuntimeServices/Private/Input/InputSubsystem.cpp:27–32,82–98` 接入窗口。`Core/Include/Core/Event/EventBus.h:221–249,269–294` 的立即派发在发布者线程执行。类型订阅先作快照，通道与类型分开派发。`Core/Private/Event/EventBus.cpp:79–138` 在互斥下交换延迟队列，释放锁后消费。回调期间新入队事件留给后一次泵送。已复制的订阅和业务对象的生存期仍由调用契约负责。通道短路反例见 R15。

`Core/Private/Job/ThreadPool.cpp:63–100` 使用条件变量等待工作和排空。JobSystem 有内联路径、worker 任务与显式主线程完成队列。`JobSystem.cpp:53–105` 的完成回调需要宿主消费，不应把队列入列当作业务成功。JobGraph 在锁内标记 ready，锁外提交，用依赖计数唤醒后继。等待所有线程池任务结束不代表逻辑图成功，见 R09。`ResourceManager.cpp:3815–3822,4263–4297` 另有资源 owner 的完成处理规则，不能与通用主线程回调混为同一队列。

## 3　从文件到首个可见实体

```text
Source / profile → RVXCook → staged .rva + V2 manifest → 运行时 reader 复核 → 发布
  URI + domain + type → AssetKey → 缓存命中 / 合并请求 / 新 requestId
  worker              → 准备不可变数据、依赖与内容身份
  owner               → 验证 → 依赖与根提交 → Ready 通知
  ResourceSubsystem   → reserve / upload → 等待 Render handle 到达可用状态
  coordinator         → 隐藏接纳、检查绑定 → 可见性写版本 → 冻结和发布
  proof gateway       → 匹配有效候选与呈现进度 → 确认或继续等待
```

`Docs/rvxcook-workflow.md:1–18,97–112` 定义域与校验。`AssetContracts/Include/AssetContracts/ResourceLoaderRequest.h:11–16`、`ResourceManager.cpp:3293–3528` 决定加载器和合并方式。`EcsSceneAssetLoadCoordinator.cpp:525–584,745–772,1120–1139` 跟踪模型接纳及呈现之后的延迟解码。精确证明按 Scene、根及成员句柄和写版本匹配。`EcsSceneRenderProofGateway.cpp:952–1077` 对环境还核对唯一 skybox。

### 资源寿命的两条时间线

|时刻|CPU 对象与闭包|GPU 及观察者|
|---|---|---|
|加载|资源强引用保障对象寿命，residency lease 固定依赖闭包。|reserve 后的句柄带代际。CPU Ready 和 GPUReady 有时间差。|
|移出场景|停止新采用，提交移除意图。|持有最后一次发布身份，等待匹配的移除凭证和实际呈现进度。|
|归还租约|共享者仍在时无需最终卸载。最后租约产生精确 closure generation。|R03 的重获发生在 CPU 卸载提交之前，此时旧回执也需要结算。|
|退役准入|`ResourceManager.cpp:2678–2708` 先捕获代际后触发 BeforeUnload。CPU 可再发布同键新对象。|旧句柄仍可能 Evicting。R04 的重获发生在这里。旧 reservation 脱离活动表不代表物理槽已可复用。|
|完成|更新线程消费终态，Scene 查询并确认自己的 token。|`RenderResourceReservationDirectory.cpp:214–258` 及 `ResourceSubsystem.cpp:897–916` 按精确旧代处理回收，不能只按 AssetId 删除。|

## 4　渲染中的三种顺序

```text
FrozenSceneSnapshot
  ├─ 可靠增量（revision）→ RenderSceneDatabase ──────┐
  └─ 视图包（sequence + requiredSceneRevision）─────┴→ ApplyFrameV5
      → 可见性 / 排序 / DrawPlan → feature 配方 → 录制描述
      → RenderGraph DAG / 生命周期 / barrier → 批次 → 物理队列
      → 提交确认 → GPU 完成后回收
                  ↘ 合格呈现后提交历史
```

**场景与帧。** 桥按 Scene、槽位、generation、类型和子槽生成身份并检查碰撞。提取允许增量、仅视图、全量重置，候选在实际回执后确认。最终变更按 ID 排序，不能由此推断内部哈希表的访问顺序固定。见 `EcsFrozenSceneBridge.cpp:299–335,365–375`、`EcsFrameExtractor.cpp:944–959,1582–1588,1847–1862`、`RenderContracts/Private/RenderSceneUpdate.cpp:78–102`。

**绘制与功能组合。** Forward+、Deferred、Hybrid RT 决定功能和 pass 的组合。Direct、IndirectGrouped、GPUResidentScene 是独立的逐视图、逐 pass 提交决策。Auto 受资格、能力、数据就绪和 packet 适用范围约束，Direct 仍可承担同一帧的部分工作。CPU 为 Direct 和透明物提供最终可见性和排序，GPU 侧从较粗的候选集开始。完整静态复用检查对象与资源修订、上一帧连续性和相机参数。相机移动仍可复用不可变 packet 源，但需要重算深度、可见性及排序，并封存当帧结果。见 `SceneDrawPreparation.cpp:600–644,1140–1164`、`RenderPolicyResolver.cpp:633`、`RenderFeatureRegistry.cpp:818`。

**图、队列与后端。** 每帧创建新图，导入持久资源的访问快照，声明读写并导出目标。编译从写入导出或导入资源的 pass 回溯裁剪，建立依赖、拓扑排序、计算生命周期和 barrier。Executor 校验图身份、录制代数和 plan hash，一次性消费计划，取得 transient lease、视图和执行对象。DX12 报告 Graphics、Compute、Copy 三个物理域，Vulkan 按实际队列与 family 合并共享的域。多队列计划将叶批次汇聚到终端 Graphics 批次，供帧完成与回收使用。见 `RenderGraphCompiler.cpp:1834–2020`、`RenderGraphExecutor.cpp:1539–1559`、`RenderGraph.cpp:709,1020–1026`、`VulkanDevice.cpp:1640`。

**三种确认。** 成功提交后确认 GPU 访问状态，提交前中止则回滚。帧槽等完成令牌后才能回收图、命令上下文和资源引用。对象、风、TAA 等历史另需匹配合格呈现。`SceneRenderer.cpp:3671,3855,4017–4022,4118–4190,4457`。三者有先决条件，GPU 完成和 Present 返回的先后不能靠 CPU 帧号猜测。

## 5　终止路径

1. 宿主收回请求、实体和 World。`S/SampleRunner.cpp:10899–10960,11058–11067,11265–11276` 会多次推进退出。
2. `Engine.cpp:628–673,778–818` 让正在移除的 World 获得发布机会。`WorldEcsRuntimeComposition.cpp:805–945` 保留处理器继续 Tick，先处理模型/环境协调器，再对剩余直接实体请求销毁。必要时相机最后移除。
3. 实体经 Alive → PendingDestroy → CleanupRequired → Retiring → Recyclable，回收后旧 generation 失效。`SceneEcsRuntime.cpp:2285–2356`、`Tests/EcsCleanupValidation/main.cpp:11–49`。资源闭包、Render 和功能侧确认不可互相代签。
4. `Engine.cpp:371–498` 在 World 未清空时保留状态。满足条件后停止渲染，释放共享对象，逆序撤销子系统，完成作业池清理。特殊失败不得用强制清表掩盖。

排查等待先看活动 World 与 pending 集合，再看缺失的 cleanup 位、旧 lease token、移除屏障和最后呈现身份。R02、R03、R05、R06 的表面现象都可能是“多 Tick 几次仍没退出”，修复点分别在确认方、闭包终态、World 调度、提取器。
