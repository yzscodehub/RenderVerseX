# 04　专项审核与性能证据

[后续渲染框架专项](RenderingFramework.md) 深入检查场景凭证、表面代际、Vulkan 失败路径和同帧重复构造。下文保留第一轮历史数据。

[总览](README.md) · [模块清单及依赖](Dependencies.md) · [具体问题](TechnicalDebt.md) · [方案](Recommendations.md)

下文的源码短路径除注明外相对 `Source/Runtime/`。通过类型名可定位模块；[依赖表](Dependencies.md) 给出 47 个模块的物理根。能力状态沿用当前机器清单，与已运行的验证分列。

## 一　Core / Geometry / HAL / RuntimeServices

- **类型与内存。** `Core/Include/Core/Types.h` 集中基本类型。`Core/Include/Core/RefCounted.h:24–47` 的 relaxed AddRef 要求调用者已经持有活引用，acq_rel Release 在最后一次释放时保护销毁次序。它并未保护同一智能指针变量被多线程同时写。R08 关注的是对象替换顺序。`Core/Private/Memory/Allocators.cpp:85–109,115–182,194–230,272–302` 提供线性、池、帧和栈式分配。检索没有证实这些自定义分配器主导渲染热路径。先量分配与高水位，再决定是否采用帧槽 arena，跨帧持有的引用不能绑到 CPU 当帧 reset。
- **事件与任务。** 调度锁只负责领取工作，执行与完成分开。EventBus 的 shared_mutex 和复制快照允许回调期间变更订阅，代价是复制、过滤和通道排序。`EventBus.cpp:79–138`、`EventBus.h:221–249`。按每类事件的发布率、订阅数和捕获大小计数后再讨论优化。R09、R15 给出可复现的失败语义差异。`HAL/Include/HAL/Window/WindowEvents.h` 的三个窗口事件走 Default，Core 的窗口事件显式使用 Window。观察到 HAL 事件 Window=0、Default=3、All=3、类型 resize=1。未找到必须合并两者的契约，因此不建议直接改通道。
- **几何与平台。** Geometry 只依赖 Core，可复用几何计算，无须触及 GPU。`HAL/Private/GLFW/GLFWWindow.cpp:7–16,33–57` 隔离 Win32、Metal layer、X11 与 Wayland。RuntimeServices 只依赖 Core 和 HAL，负责窗口、时钟、输入和相机控制。图像格式与呈现策略由 RHI 决定。这是应保留的分工。

## 二　ECS / Scene / World / Engine

- `ECS/Include/ECS/Entity.h:17–86` 将 SceneRuntimeId、Handle 和带弱寿命的 EntityRef 区分。`FragmentPool.h:52–81,92–129,141–157` 的 sparse 索引配 dense 实体和值数组，另有启用标志和版本。交换尾项删除提高紧凑性，会改变物理次序。`Query.h:86–146` 由最小必需池驱动，跨池读取依赖稀疏索引。对固定回放敏感的路径应显式选稳定序，普通遍历无需无条件排序。
- `Scene/Private/ECS/SceneEcsRuntime.cpp:192–211,1010–1042` 用锁、提交序号和屏障隔开并发生产与单 owner 修改。安全来自这条访问纪律，不能从任务池存在推断 Registry 能并发写。`SceneSpatialIndex.cpp:88–145,198–260` 在多变化时可能重建，点和盒查询仍扫描。未测查询数与命中率之前，空间树替换收益无法确定。
- 事务原子性有价值，R12 的成本在发布前解析。对当前 `Commands.cpp` 的临时副本仅给 find_if 谓词加计数，命中位置求和与实测一致。交错创建、先全建后倒序 Add 两种顺序得到同样总量。默认实体每项 8 次，结果如下。

|实体数|单次 Add / 实体|默认 Spawn / 实体 8 次|相对上一档|
|---:|---:|---:|---:|
|512|131,328|1,050,624|—|
|1,024|524,800|4,198,400|约 4 倍|
|2,048|2,098,176|16,785,408|约 4 倍|

`Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp:3925–3943,4690–4723` 大批初建另加 3 个片段。若单次事务成功、每实体 11 次引用，10,000 个为 550,055,000 次，100,000 个为 55,000,550,000 次。这两行是公式外推，未实际运行这些规模，比较次数不能折算为帧时间。

- `World/Include/World/World.h:44–86` 有意保持为 Scene 和相机的所有者。Engine 负责组合与时间。20 条依赖主要反映真实组合职责。当前不应引入覆盖所有功能的 World 外观。应收紧的是回执归属、可用清理方与排空选择，见 R01、R02、R05。保留普通 Tick 继续推动销毁及失败保留证据的策略。

## 三　资源与开发工具

|模块群|强项|限制与复核入口|
|---|---|---|
|AssetContracts / ResourceRuntime|请求键按域、类型、解析路径区分，worker 只准备。依赖先于根通知。强引用、lease、Render 代际有不同语义。|`ResourceManager.cpp:3293–3528,3815–3822,4263–4297`。R03 是 CPU 事务前取消结算，R04 是 CPU 发布后 GPU 重建，R14 是订阅准入，不能用同一个清缓存动作处理。|
|ResourceSceneAdapters / RenderExtraction|模型与环境延迟可见，证明要求 Scene 与准确写版本。Bridge 产生值身份并检测冲突。|`EcsSceneAssetLoadCoordinator.cpp:525–584,745–772` 与 `EcsSceneRenderProofGateway.cpp:952–1077`。R06 只在当前被持有的旧 sky 先提交屏障时复现，晚申请由历史证据覆盖。|
|AssetImport / ResourceSource / AssetPipeline|导入器和源监控留在开发侧，cook 重新读取 staged manifest。|`Source/Developer/EngineDevelopmentComposition/Private/EngineDevelopmentComposition.cpp:215–240`。对照 `Engine/Private/ShippingRuntimeComposition.cpp:14–35`，产品设置 cookedRoot 并关闭热重载。|
|ShaderContracts / ShaderRuntime / ShaderCompiler|编译器和 cooked provider 分开，shader 描述值由双方共享。|材质布局、绑定和 shader catalog 更新需要配套负例，不能用加载源文件的成功来证明 Shipping 完整。|
|RVXCook / RVXAnimationDerive / DebugTools|命令行复用 AssetPipeline，诊断属于开发库。|`Docs/module-boundaries.md` 规定合法方向。工具版本、源身份、输出 manifest 和目标机读取要一起核查。|

资源高水位不能只看缓存里根资源的个数。应分别记录不可驱逐依赖字节、解码预留、pending payload、已上传但仍在退役的 GPU 字节和最长等待年龄。`ModelTextureStreamingService.cpp:14–24,91–142` 已有并发和预留控制。`ResourceManager.cpp:2570–2599` 与 `ResourceCache.cpp:291–308` 中的扫描仅作为大闭包测量点，未实测其占比，不建议立即更换容器。

## 四　Render / RenderContracts / RHI 系列

1. **配方和扩展。** `Render/Private/Features/DefaultRenderComposition.cpp:283–294` 检查必需 Adapter。`AmbientOcclusionFeatureAdapter.cpp:98–114` 与 `DeferredRecipeFeatureAdapter.cpp:985` 展示生产者与消费者约束。新增 pass 前先说明生产什么、依赖什么、失败如何处理、何时提交历史。只新增注册项无法自动满足这些约束。
2. **CPU 与 GPU 分工。** `Renderer/SceneDrawPreparation.cpp:600–644,1132–1172` 有静态复用和移动视角重算。`GPUDriven/GPUCulling.cpp:5594–5598` 与可见性明确限制对象级 Hi-Z，反射用深度金字塔不构成对象遮挡已接入的证据。`SceneRenderer.cpp:2122–2156` 的植被风路径还要求单快照、关闭 GPU lane 与实例化。保留 Direct 作为核对路径，按真实适用范围评估间接绘制。
3. **图和同步。** `Graph/RenderGraphCompiler.cpp:1908–2020,2247–2285` 的调度依赖按逻辑资源，barrier 有更细的范围信息。只读跨物理域仍可能移交所有权。不能因只读就删边。`Graph/RenderGraph.cpp:1020–1026` 先构造 PassDiagnostic 再生成提交计划，属于可直接验证的耦合，未测得它的独立成本。逐帧缓存整张图会带入旧 handle、初始 access 和捕获对象。
4. **并发选项。** `Render/Include/Render/Graph/RenderGraph.h:120–127` 的显存别名、并行录制默认均关闭，`SceneRenderer.cpp:5920–5937` 主入口没有打开。`RenderGraphExecutor.cpp:1427–1470` 还要求同层有可并行批次及足够 worker。多 GPU 队列、CPU 绘制准备任务、并行录制是三个不同开关。诊断用 GraphicsOnly 时间戳不能外推普通多队列 FPS。
5. **后端隔离。** `RHI/Include/RHI/RHIDevice.h:91–113` 定义设备接口，`RHI_BackendFactory/Private/RHIBackendFactory.cpp:27–57` 条件创建。DX12 在 `DX12Device.cpp:1202,1277` 管队列与能力，Vulkan 在 `VulkanDevice.cpp:484–490,1640` 管设备选择和队列，Metal 的资源实现见 `MetalDevice.mm:211–221`。DX11 和 OpenGL 走兼容范围，OpenGL 上下文见 `OpenGLDevice.cpp:218`。本次没有运行任何后端资格测试。

### 真实历史数据的可用范围

对 `build/win_x64_release/ShowcasePerformance/<runId>/summary.json` 的 5 组、20 个 `frames.json` 逐一校验 SHA-256，检查每轮 tick 61–360 和帧率、P95、预算结果。每组 4×300，共 6,000 个间隔。DX12、2560×1440、Realtime、Deferred、Direct，前 60 帧预热。帧率为 1000 除以平均间隔毫秒数，分位数用升序第 ceil(0.95N) 位。时钟是连续原生 Present 返回间隔。按 `Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md:27,86–94`，每轮需同时达到 60 FPS 和 P95 ≤16.67 ms。

|runId / 程序前缀|合并 FPS|合并 P95 ms|四轮 P95 毫秒|达标轮数|超预算间隔|
|---|---:|---:|---|---:|---:|
|street60-10-road-bench · E9C1F54838BA|70.43|15.2136|15.2333 / 15.3810 / 14.6994 / 15.2160|4/4|9|
|street60-10-bench · E9C1F54838BA|62.54|17.2371|17.4739 / 17.1175 / 17.3894 / 16.6245|1/4|134|
|street60-10-tour-bench · E9C1F54838BA|37.24|28.4260|28.9195 / 28.5653 / 27.8915 / 27.9034|0/4|1,200|
|tourcpu-g-serial-bench · 7C3BA266AB6A|57.85|19.1794|18.6064 / 18.8572 / 19.6708 / 19.0845|0/4|835|
|tourcpu-g-tour-bench · 7C3BA266AB6A|68.54|16.1806|15.7829 / 15.8623 / **17.5846** / 15.8338|3/4|36|

后两组程序相同，分别关闭和开启提前准备，GPU Scene 分配均为 2,686,976 字节。接受帧 CPU 均值约 14.025 和 14.029 ms，GPU 终端跨度 7.152 和 7.425 ms。结果符合主机重叠减少等待的解释，无法证明单次处理变快。开启组图构建、编译、录制均值约为 4.332、0.382、4.717 ms。最慢 60 帧对应 5.395、0.408、5.311 ms。图编译并非这份记录中最重的阶段。子计时存在嵌套，CPU/GPU 有重叠，不做相加归因。

`build/RenderQuality1212/tourcpu-g-comparison.json` 说明另一个 ref 组有并发编译负载，故未将其作为因果基线。不同程序、不同相机不可认定为同条件加速。没有完整路线画质等价结论，没有当前源码、Vulkan、Metal 或 GPU Driven 的新性能成绩。R13 只建议下一步实验。

## 五　具体游戏功能与接入深度

|模块|标准路径与局限|
|---|---|
|Physics / PhysicsSceneAdapters / Animation / AnimationSceneAdapters|`WorldEcsRuntimeComposition.cpp:148–196` 建立每 World 的 Built-in 物理桥和动画桥。物理固定步回写变换。`PhysicsEcsBridge.cpp:145–169` 区分盒、球、胶囊和未覆盖的形状。动画使用共享资产和评估器，按实体及刚体身份限制 root motion。Jolt ECS 不在标准组合。|
|Particle|`ParticleEcsRuntimeGateway.cpp:176–216,503–557` 取得精确租约，CPU 模拟并生成值包。TranslucencyFeatureAdapter 调度 billboard，`ParticleFeaturePass.cpp:2253,2429` 存在绘制调用。`:4075` 的 metadata-only 拒绝不能否定前面路径。`Tests/ParticleNativeValidation/main.cpp:589,596` 为待运行入口。|
|Water / Terrain / Nature|`WaterEcsRuntimeGateway.cpp:89,346` 和 `WaterFeaturePass.cpp:1174` 有 Gerstner 生产与消费。`TerrainEcsRuntimeGateway.cpp:48–81` 缺资源高度场与材质契约，`TerrainPass.cpp:54` 尚待启用。`Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp:361–371` 的 NatureScene 与 river 路径是另一条接入方式。|
|Audio / Scripting|`AudioEcsBridge.cpp:123,212,958`、`ScriptEcsBridge.cpp:74,217,965` 有播放、Lua 和确认逻辑。`WorldEcsRuntimeComposition.h:78–80` 的两个 gateway 默认空，`Engine.cpp:578–595` 未传入。注册独立子系统仍需显式接上 World 桥。|
|UI / AI / Networking|`UIRenderer.h:298` 输出后端无关值包，`UIPass.cpp:102` 提供 Render 消费路径。UI 为可选项。AI 和 Networking 各有库，默认组合未接入。`Networking/Private/Replication/ReplicatedObject.cpp:217` 的 authority request 仍有待办。|
|Samples / Tests / Editor|样例是运行证据的宿主，有限帧、交互、捕获和压测策略在 SampleRunner 集中。单测可隔离多数协议，但夹具能手工补确认，需组合测试防止误判。Editor 属于延后范围，未对其可运行性打分。|

粒子展示了一条值得复用的清理路径。`ParticleEcsBridge.cpp:542–608` 处理侧表、实例和快照，`EcsRenderEntityRetirementCoordinator.cpp:234–316` 另守护 Render 域。两条确认各有依据。R02 的修正不应以默认全域成功代替这些条件。

## 六　构建、第三方库和验证

`vcpkg.json` 中 GLFW、GLM、spdlog、gtest 支撑基础层，tinygltf、stb、tinyexr、mikktspace、可选 ufbx 支撑内容管线，Lua 5.4.7 override、sol2、miniaudio、asio、Jolt、Recast 服务独立功能。Windows 还有 DXC、Agility、D3D12MA，Windows/Linux 有 Vulkan 相关包，macOS 走相应 shader 转换依赖。manifest 包存在只说明依赖可被安装。Shipping 还要检查 PE 延迟导入、Linux 动态表或 macOS 动态库，参见 `Docs/shipping-validation.md:35–43`。

`Docs/build-truth.md` 要求每个测试恰有一个主 lane，空选、跳过、缺报告和错误均失败。Architecture 的结构通过无法证明 Shipping 的画质声明，也不能证明 CI 真的选对设备。R10、R16、R17 分别给出配置、子进程环境和选择过滤器的反例。本次没有重新配置项目，不把存在的 CMake 清单当作完整构建成绩。

## 七　逐项能力登记

|能力|所属模块|状态|组合方式|Shipping 支持|
|---|---|---|---|---|
|core|Core|integrated|engine-required|是|
|hal|HAL|integrated|engine-required|是|
|rhi|RHI|integrated|engine-required|是|
|render|Render|integrated|engine-required|是|
|scene|Scene|integrated|engine-required|是|
|ecs|ECS|integrated|engine-required|是|
|world|World|integrated|engine-required|是|
|animation|Animation|integrated|engine-required|是|
|physics-built-in|Physics|integrated|engine-required|是|
|particle-runtime|Particle|partial|engine-required|否|
|particle-rendering|Render|partial|engine-required|否|
|water-runtime|Water|partial|engine-required|否|
|water-rendering|Render|partial|engine-required|否|
|terrain-runtime|Terrain|partial|engine-required|否|
|terrain-rendering|Render|partial|engine-required|否|
|cooked-shader|ShaderRuntime|integrated|engine-required|是|
|cooked-resource|ResourceRuntime|integrated|engine-required|是|
|audio|Audio|partial|engine-required|是|
|scripting|Scripting|partial|engine-required|是|
|ui|UI|partial|runtime-optional|否|
|ai|AI|experimental|not-composed|否|
|networking|Networking|experimental|not-composed|否|
|physics-jolt-ecs|PhysicsSceneAdapters|experimental|not-composed|否|
|editor|Editor|deferred|not-composed|否|
|pie|Editor|deferred|not-composed|否|
|local-player|Engine|deferred|not-composed|否|
|replay|Engine|deferred|not-composed|否|
|dedicated-server|Engine|deferred|not-composed|否|

表据 `Docs/engine-capabilities.json` 原样提取状态。shippingSupported 是能力契约字段，和“某模块出现在产品链接闭包”不同。未登记为独立能力的模块也可能有大量工作树实现。
