# 01　现有架构与设计取舍

[总览](README.md) · [依赖](Dependencies.md) · [运行时序](RuntimeFlow.md) · [模块审核](ModuleReview.md)

> 真正需要理解的是一次跨线程交接由谁承诺、由谁完成。一条 EntityHandle 不能说明它属于哪个 Scene，一次成功 Submit 也不能证明用户看见了画面。大部分底层结构已经表达了这些区别，出问题的地方集中在组合模块替调用者做决定的时候。

## 1　从产品看源码

RenderVerseX 是 C++20、运行时优先的跨平台引擎基础。可以沿两个入口读代码。交互入口从 `Samples/Common/Private/SampleRunner.cpp:6633–6801` 进入，贯穿开发态资源、场景和渲染。产品验证入口从 `Tests/ShippingConsumer/main.cpp:406–471` 进入，只消费 cooked 产物。两者共用 Engine、World、ECS 和 Render。工具链先生产资产，独立于帧循环。

|物理位置|回答的问题|现行契约和读码入口|
|---|---|---|
|`Source/Runtime`，36 个清单模块|引擎在目标机上拥有什么|Core / ECS / HAL / RHI 是底层。World 拥有模拟数据。Engine 组合运行依赖。Render、ResourceRuntime 通过值契约协作。各功能有独立的接入条件。|
|`Source/Developer`，6 个|源文件怎样变为可供运行的内容|AssetImport、ResourceSource、ShaderCompiler、AssetPipeline、DebugTools、EngineDevelopmentComposition。见 `EngineDevelopmentComposition/Private/EngineDevelopmentComposition.cpp:215–240`。|
|`Source/Programs`，2 个|谁为工具提供命令行入口|RVXCook 和 RVXAnimationDerive 都复用 AssetPipeline。不要把程序入口链接到 Runtime。|
|`Samples`、`Tests`、`Editor`，各 1 个清单模块|谁组合、谁证明、谁延后|Samples 承载真实场景与观测，Tests 含单测、集成、原生验收和独立 Shipping consumer。Editor 在 `CMakeLists.txt:91–93` 被显式延后。|
|`cmake/`、`Scripts/`、`Docs/`、`.github/workflows/`|依赖和能力靠什么约束|模块策略和生成清单共同约束物理依赖。能力以 `Docs/engine-capabilities.json` 为准。测试定义、运行产物、当前源码分别核对。|

`CMakeLists.txt:1–14,39–93` 要求 CMake 3.25+、C++20，分开开发库、程序、样例、常规验证及 Shipping 产品开关。Samples、Programs 和常规 Tests 需要开发库。Shipping Tests 是独立组合。`CMakePresets.json` 版本 6，Windows 基础配置用 VS 2022 x64 和 vcpkg toolchain。Linux 与 macOS 另有预设。`vcpkg.json:5–96` 以平台表达后端依赖，FBX 是开发特性。完整目标闭包与包安装集合是两种口径。

## 2　对象、类型与状态所有者

|状态|唯一能够决定其含义的模块|持有和访问规则|
|---|---|---|
|子系统实例与启动顺序|`Core/Include/Core/Subsystem/SubsystemCollection.h:107–161,269–292,730–824`|`unique_ptr` 集合拥有对象，类型和名称表、排序向量为观察者。依赖图决定初始化，已初始化前缀可撤销。虚调用主要跨子系统粗粒度接口。|
|World、全局渲染组合、动画和特效网关|`Engine/Include/Engine/Engine.h:346–378`|按名称的 `std::map` 持有 WorldEntry，每项含 World、运行组合、累积时间及退出状态。字段声明顺序使共享依赖活得更久。`World*` 只是借用，擦除后失效。|
|Scene 和相机|`World/Include/World/World.h:17–90`，`World/Private/ECS/WorldEcsCameraService.cpp:29,112,220`|World 持有 Scene 以及相机访问入口。WorldFeatureConfig 控制物理、动画、粒子、水、地形。新建按名复用时校验 features，不能依靠同名调用重配 physics 参数。|
|实体槽位与片段|`ECS/Private/Registry.cpp:232–261,287–320`，`ECS/Include/ECS/Fragment.h:9–32`|槽位和 generation 一起判活。Scene 身份另算。Fragment 约束为标准布局、可平凡复制、非多态。这并不会自动赋予裸指针跨帧寿命。读写访问声明及写入版本支撑增量。|
|资源对象、依赖闭包、设备表示|`ResourceRuntime/Private/ResourceManager.cpp:2306–2414,2678–2708`，`ResourceRuntime/Private/ResourceSubsystem.cpp:774–839,897–916`|对象引用、闭包租约和 Render handle 保护的范围不同。释放最后一份租约先交给 owner，旧 GPU 代仍可处于退役中。|
|帧、访问状态与历史|`Render/Private/Context/RenderContext.cpp:311–313,531–581,944`，`Render/Private/Renderer/SceneRenderer.cpp:4017–4022,4118–4190`|提交决定访问状态，GPU 完成控制帧槽复用，合格呈现决定历史。提交失败、窗口失效、设备丢失要分别推演。|

上述路径相对 `Source/Runtime/`。另有两套容易混淆的机制。`Core/Include/Core/Serialization/PropertyReflection.h:67–71,141–197` 用描述符、类型索引、`std::any` 与读写函数做动态属性访问。ECS 查询直接基于模板片段池。没有证据表明后者在逐实体遍历中依赖前者。`Core/Include/Core/Services.h:49–144` 确实提供全局类型注册表，但本次在 Runtime 和 Samples 搜索 `Services::Get/Register` 的匹配集中于定义、示例与自身辅助类。实际跨实例风险优先看 JobSystem、EventBus、Time 和日志。

### 三个最容易混淆的事实

1. **通过检查并不等于启用。** 47 个清单模块里，Windows Release 只有 45 个启用。库被编译、被目标链接、被 Engine 装配、运行时确实产生有效画面，分别需要不同证据。
2. **命令 Applied 不保证回收。** 它可以只代表已禁止实体参与模拟。后续每个实际持有方要确认，再进入可回收阶段。详见 [R02](TechnicalDebt.md#r02)。
3. **可替换的是视图帧。** 有序场景更新、移除凭证、不可被跳过的精确捕获保有各自语义。错误地把这一切折叠进单调的“当前帧”会破坏资源与历史。

## 3　演进记录

下表依据本地 `git show -s --format="%h %ad %s%n%b" --date=short <hash>` 以及路径历史。引号内为提交标题中的原文。未访问外部 PR，当前本地记录没有回答的设计动机标为推断。

|日期|记录|可得结论与推断边界|
|---|---|---|
|07-03|`6e36b0a6` “make job graph waits event driven”|等待改为事件驱动。未说明异常节点怎样通知失败，不能推断任务保证不抛异常。|
|07-18 至 07-22|`423ac2ff` “add completion-token retirement queue”，`0949172c` “cut over rhi completion ownership”|完成证据与退役责任逐步移向明确的持有者。推断其价值在于隔离驱动/多队列异步完成。|
|08-16|`b2b154cd` “replace legacy object model with ecs runtime”，`5650ae38` “compose ecs world runtime and feature bridges”，`4826b765`、`4dfb55e5`|纯 ECS 拓扑和桥接是明确迁移结果。没有找到改成全局 Actor 层能解决当前回执丢失的证据。|
|08-20 至 08-21|`17766a0c`、`c8f29d8b` “enforce cooked-only product closure”，`48f2115b` 至 `0af50b31`，`674920b4`|组合、Shipping 闭包、物理布局和旧脚手架清理连续完成。现在仍由 manifest 和 inventory 落实。|
|08-21|`07d71198` “enforce instance-owned prepare-only loading”|资源准备与发布分离是明确方向。工作线程直接改缓存会重新引入跨线程所有权。|
|08-29 至 09-03|`819cc46c` “centralize renderer composition ownership”，`0aaddeaf` “reserve transient resources per frame slot”，`25531788` “drive taa jitter from presented history”，`5da212be` “retain configuration-bound instancing”|组合、帧槽及历史均有独立决策。没有记录把某一实例化策略定义为所有场景的最优解。|
|09-12 至 10-22|`95b2c865`、`a38fbb8b`、`5bb6479a` “complete GFX26 guarded refraction and temporal stability”|透明运动、配对深度与折射的来源约束持续增加。当前未提交的绘制准备、Bistro 和工具链变化单独审核，不能全部归因于最后提交。|

取样范围为 2026 年，最近 120 个提交从 `fbf42357` 到 `5bb6479a`。运行 `git log -120 --format= --name-only` 后按完整路径统计，SceneRenderer.cpp 出现 31 次，SampleRunner.cpp 26 次，RenderPassRecordContext.h 23 次。它们是关联变更的优先取样点。频率本身不能证明模块设计差。没有发现仓库级 GLOSSARY.md 或 Docs/adr 记录，采用现行契约、真实类型名和历史标题。Docs/RVX-NG 的规划未计为已实现能力。

## 4　接口深度和删除测试

这里把 **Module** 理解为通过 **Interface** 暴露行为的单元。Interface 包括顺序、失败、寿命和成本。**Implementation** 能藏住多少调用者必须知道的规则，决定 **Depth**。**Seam** 是替换行为的位置，**Adapter** 是该位置的具体实现。下表从调用者得到的 **Leverage** 和修改的 **Locality** 判断是否值得改变。

|删除或替换什么|复杂度会去哪里|判断|
|---|---|---|
|EngineDevelopmentComposition / ShippingRuntimeComposition|每个宿主都要知道源导入、shader 工厂和运行模式。已有两种真实 Adapter。|保留此 Seam，把依赖和错误注入测试留在同一个 Interface。|
|RenderGraph 状态跟踪或完成令牌|每个 pass 和后端都得各自决定 barrier、跨队列移交与帧槽安全。|保留深 Module。优化调度前用反例证明放宽条件安全。|
|默认 AO Adapter|Deferred lighting 等消费者仍要求属于当前帧的输出。|若确需无 AO 路径，用能给出合法中性值与来源的实现验证，不随意注销。|
|SceneCommandBuffer 的回执解析|调用者需要保存并验证 Scene、槽位、代际和提交状态。|把身份验证集中到录制与回放共享的判定，提升 Locality。|
|SampleRunner 的下一帧预测|在真实接收处绑定即可消除外部猜测，精确捕获不需要更松的规则。|删除预测能直接减少调用者知识。|
|全局 ResourceManager 外再加统一资源外观|现有租约、GPU 代际和受理顺序仍要处理。|不加转发层。先把旧回执的终态与新发布意图放回真正的持有方。|

## 5　最值得保留的十个设计

1. 允许依赖、配置目标、Shipping 闭包三层核对。定位见 [依赖实测](Dependencies.md)。
2. 开发与 cooked-only 双组合，move-only 依赖让所有权可以追踪。`EngineRuntimeDependencies.h` 与 `Tests/EngineEcsWorldOwnershipValidation/main.cpp:26–30`。
3. 子系统依赖排序与局部失败前缀回滚。`SubsystemCollection.h:269–420,783–814`。
4. Entity generation 与跨 Scene 引用身份分工。`Registry.cpp:257–261,315–320`。
5. 稀疏集片段、按最小池遍历与显式稳定查询。`ECS/Include/ECS/Query.h:86–146`。
6. 批处理先提交后公布句柄，保留事务失败时无可见前缀。`ECS/Private/Commands.cpp:325–400`。
7. 工作线程只准备，owner 统一校验、缓存与通知。`ResourceManager.cpp:3815–3822,4263–4297`。
8. 冻结快照、可靠场景增量与可替换视图包分离。`RenderThreadRuntime.cpp:750–813,1665–1714`。
9. RenderGraph 负责访问、生命周期及跨队列依赖。GPU 对象经 IRHIDevice 操作。`RenderGraphCompiler.cpp:1834–2020`。
10. 以提交、完成令牌和合格呈现分别驱动状态、回收与时间历史。`SceneRenderer.cpp:3855–4190`。

## 6　把问题追溯到具体行

以 [技术债](TechnicalDebt.md) 每项首段源码为锚点，使用 `git blame -L 起行,止行 --line-porcelain -- 文件` 核对。下表列出仍在这些位置的主要来源。它回答写入时间和当时的变更主题，不能证明整条反例最初就是由该提交引入。相互作用通常横跨多次变更。

|问题|原始记录|解读|
|---|---|---|
|R01、R02、R12|`b2b154cd`，ECS 迁移|回执、销毁默认值和事务查找都能追溯到迁移。批量规模或多场景假设在标题中没有说明。|
|R03、R04、R14|`1af34c9e` “add content-addressed ecs asset pipeline”，`c9cd0795`、`19dedfc4`，`97a2b0c9` “add coalesced prepared async loading”|缓存所有权、渲染发布、事务替换和订阅合并来自不同工作。应交叉测试取消、卸载及重获，不能视为已经共享一个代际模型。|
|R05、R06、R11|`5650ae38`、`4826b765`、`10af1825` “migrate qualification scenarios to ecs runtime”|活动 World、精确提取和样例等待均早于当前工作树。没有把多 World 问题归因于本次性能改动。|
|R07、R08、R09、R15|`4b35e46e` 等启动路径记录、`bbeb8ed1` “Checkpoint local engine adjustments”、`6e36b0a6`、`2b77c03c` / `0014e031`|启动路径有多次贡献。Ref 和早期事件提交信息较粗，无法断言作者有意禁止自重置或跨列表消费。|
|R10、R16|`c8f29d8b`、`cdc7b5f6`、`8d5f36fa` “harden immutable receipt contracts”|质量常量、配方默认值和验证环境的来源分离。推断适合在入口与输出的交叉点加契约测试。|
|R13、R17、R18|提前准备首段含未提交行，RTGI 注册段为未提交行。录制头来自 `8e07c504`、`4826b765`、`3e90ae83` 等多次演进。|提前准备和硬件选择要绑定工作树。头文件的改动分布支持优先做一次编译实验，不能证明拆分一定有收益。|
