# 02　依赖关系与构建影响

[总览](README.md) · [按模块查看图](ArchitectureReport.html#deps) · [专项审核](ModuleReview.md)

**结论**　在三份现有 Windows 清单上，实际一方目标图、折叠后的模块图都无环。Release 的 Engine 有 20 个直接依赖，Render 只直接依赖 6 个模块。单向编译图仍可形成运行时相互等待，R02–R06 都需要结合状态机分析。

## 图的口径和重算结果

箭头指向被依赖者。清单内同一对模块只算一次，去掉模块自环。目标使用仓库 `Scripts/module_policy.py` 展开别名、生成表达式、link 与 interface link。公开传播列另用 `resolve_public_target_reference` 处理，不能把静态库的 LINK_ONLY 当作公共类型传播。环检测对每个节点求传递可达集并查双向可达，独立计算目标图与模块图。数字包含 infrastructure，外部包不当成清单模块。

|本地 inventory|目标 / 目标边|启用模块 / 模块边|公开传播边|Runtime 模块 / 从其发出的边|目标环 / 模块环|
|---|---:|---:|---:|---:|---:|
|win_x64_debug · Debug|275 / 721|45 / 200|123|35 / 111|0 / 0|
|win_x64_release · Release|265 / 711|45 / 200|123|35 / 111|0 / 0|
|win_x64_shipping_release · Release|57 / 145|33 / 104|90|32 / 103|0 / 0|

本次使用已有生成清单，未重新 configure。`build/<preset>/Architecture/RVXModuleInventory-<配置>.json` 的 SHA-256 依次为

- `3e89f37422c4d096ab5ab66e9071fb464176de5dd0b304b5219750486f5f24fb`
- `d8a550590581d0e25ccc6532fb72eb4fca7b96ca31bdd00bd836db8d83fff0dd`
- `0daad626c45b857537e5c0e2f9be8a8f10ed855952342f4f7d1cb0914a249bbc`

`Docs/module-boundaries.json` 允许 290 条去自环的方向，47 个 owner 均为 unassigned。Editor、Samples、Tests 在许可图形成一个互相可达组。Windows Release 的启用范围内有 241 条许可、200 条实际直接边，Editor 与 RHI_Metal 未启用。**不能**从差额直接删除许可，需同时核对其他平台、头文件、部署组合和传递需求。按 `Docs/module-boundaries.md:8–20`，owner 字段没有建立审批制度。

```text
Samples ──→ EngineDevelopmentComposition ──→ Engine ←── Shipping 产品根（组合归属）
                   │                          ├─→ World ─→ Scene ─→ ECS ─→ Core
                   └→ ResourceSource          ├─→ ResourceSceneAdapters → ResourceRuntime
                                              ├─→ RenderExtraction → Scene / RenderContracts
                                              └─→ Render → RHI_BackendFactory → RHI_* → RHI → HAL
RVXCook / RVXAnimationDerive ─→ AssetPipeline ─→ AssetImport / ShaderCompiler
```

上图只示意主要关系，Shipping 产品根属于 Engine 模块。所有实际边见文末表和交互图。`RVX_RenderGraph` 是 Render 内部的独立链接目标。该配置下 Render 有 13 个目标，包括 Foundation、RuntimeCore、Composition、Surface、Lighting、Water、Particles、Nature、RayTracing、PostProcess 和 AnimationDeform 等。折叠后无法反映模块内部层次，已额外检查未折叠图。

## 静态关系与反向信息流

|关系|静态方向|运行时反向信息|
|---|---|---|
|资产上传|ResourceRuntime → RenderContracts，Render → RenderContracts|Engine 装配网关。Render 的终态、句柄、代际返回资源 owner，避免两边互相 include。|
|帧发布|RenderExtraction → Scene / ECS / RenderContracts，Render 不直接链接 Scene|Engine 汇集接受、应用和呈现证据。Scene 的回收依赖反馈。|
|World 与功能|Engine → World / 各 Adapter，World → Scene / ResourceSceneAdapters|处理器作用域绑定于 Scene。跨 World 资源、评估器和网关必须活到最后一个 World 排空。|
|平台|RuntimeServices → Core / HAL，RHI → Core / HAL|HAL 提供 native surface 值和代际，RHI 决定格式、present mode 和 vsync。窗口更新会使渲染器重新绑定。|
|UI|UI → Core / RenderContracts|CPU 包携带顶点、索引、命令和 atlas 值。由 Render 的 UIPass 解析句柄和设备分配。|

Engine 公开传播 13 个模块，另 7 个只见于非公开链接。Engine 直接关联广，符合装配职责。Render 的非公开方向是 RHI_BackendFactory。Core 被 37 个模块直接引用，44 个其他启用模块都能到达它。RenderContracts 直接入度 12，反向可达 24。更改核心头的扩散面值得优先控制。AI 与 Networking 在此图没有其他清单模块直接链接，不能把独立库等同于默认游戏运行时。

ShippingConsumer 的目标闭包不含根时有 44 个目标，Product 有 43 个，均触及 28 个模块。前者的 Tests 身份限于根。`Scripts/check_shipping_target_closure.py` 在已有 Shipping inventory 上通过。它回答源级目标闭包的问题。动态导入、fixture、目标程序运行和报告的真实性还需要各自的门槛，尤其见 [R10](TechnicalDebt.md#r10)。

## 头文件与编译效率

仓库模块检查器扫描了 1,600 个归属文件和 5,813 条项目 include，结果通过。额外分析只取 Runtime、Developer、Programs 的 1,290 个文件，解析 1,377 处跨模块 include，折叠成 145 条方向，无模块环，已解析项目文件的 include 图也未发现环。这个集合含所有平台源码，未按条件预处理，不能和 200 条 Windows 链接边直接相减。

|头文件|直接引用文件数|反向可达翻译单元 / 509|判断|
|---|---:|---:|---|
|Core/Types.h|201|479|保持别名和最少依赖，变更要有全量证据。|
|Core/MathTypes.h|129|326|公共数学表示会跨过几乎所有引擎层。|
|Core/Log.h|171|311|日志格式或后端实现尽量不到公共宏外扩。|
|Core/RefCounted.h|6|262|直接度低，传递影响很大。R08 应维持布局。|
|RHI/RHIDevice.h|36|174|设备能力优先走既有协定。|
|RenderContracts/RenderFrameTypes.h|34|131|修改帧值需同步生产、提取和消费。|
|Render/Passes/RenderPassRecordContext.h|28|48|自身可达 109 个项目文件，R18 建议先量增量编译。|
|Render/Renderer/SceneRenderer.h|4|4|自身可达 144 个项目文件。体积、传入负担和修改扩散不能互代。|

`Engine.cpp`、`SceneRenderer.cpp` 传递可达 210、207 个项目文件。Render → Core / RHI / RenderContracts 的文本引用分别为 223 / 141 / 104 处。`Audio/Private/ECS/AudioEcsBridge.cpp:4` 使用传递可见的 ECS。`RHI_BackendFactory/Private/RHIBackendFactory.cpp:14` 的 Metal include 有条件保护。这些是复核公共传播和条件编译的样本，未据此认定违规。实际重编需用编译器依赖与构建日志量化，不能把 479 解释为本机必重编次数。

## 复查命令

在仓库根执行。`$p` 指向从 [HTML 证据包](ArchitectureReport.html#evidence) 解压到仓库外的目录。

```powershell
py -3 -B Scripts/check_module_boundaries.py --root . --manifest Docs/module-boundaries.json --module-inventory build/win_x64_release/Architecture/RVXModuleInventory-Release.json
py -3 -B Scripts/check_shipping_target_closure.py --root . --manifest Docs/module-boundaries.json --module-inventory build/win_x64_shipping_release/Architecture/RVXModuleInventory-Release.json
py -3 -B "$p/topology.py" links
py -3 -B "$p/topology.py" includes
```

## 47 个模块的完整邻接表

“其他”表示直接边中未归入公开传播者。入度与反向闭包均按启用模块去重，排除自身。禁用项不等同零依赖。

|模块 / 目录|层|目标|直接入度 / 反向闭包|公开传播|其他直接边|
|---|---|---:|---:|---|---|
|[AssetImport](ArchitectureReport.html#module-AssetImport) · [`Source/Developer/AssetImport`](../Source/Developer/AssetImport/)|tooling|1|4 / 7|Animation, Core, Geometry, ResourceRuntime|Audio|
|[AssetPipeline](ArchitectureReport.html#module-AssetPipeline) · [`Source/Developer/AssetPipeline`](../Source/Developer/AssetPipeline/)|tooling|1|3 / 3|Audio, Core, RHI, RenderContracts, ShaderContracts|AssetImport, ResourceRuntime, ShaderCompiler|
|[DebugTools](ArchitectureReport.html#module-DebugTools) · [`Source/Developer/DebugTools`](../Source/Developer/DebugTools/)|tooling|1|0 / 0|Core|—|
|[EngineDevelopmentComposition](ArchitectureReport.html#module-EngineDevelopmentComposition) · [`Source/Developer/EngineDevelopmentComposition`](../Source/Developer/EngineDevelopmentComposition/)|composition|1|2 / 2|Engine|ResourceRuntime, ResourceSource, ShaderCompiler|
|[ResourceSource](ArchitectureReport.html#module-ResourceSource) · [`Source/Developer/ResourceSource`](../Source/Developer/ResourceSource/)|feature|1|2 / 3|ResourceRuntime|AssetImport, Core|
|[ShaderCompiler](ArchitectureReport.html#module-ShaderCompiler) · [`Source/Developer/ShaderCompiler`](../Source/Developer/ShaderCompiler/)|tooling|1|3 / 6|Core, RHI, ShaderContracts|—|
|[Editor](ArchitectureReport.html#module-Editor) · [`Editor`](../Editor/)|product|禁用|—|—|—|
|[RVXAnimationDerive](ArchitectureReport.html#module-RVXAnimationDerive) · [`Source/Programs/RVXAnimationDerive`](../Source/Programs/RVXAnimationDerive/)|product|1|0 / 0|—|AssetPipeline|
|[RVXCook](ArchitectureReport.html#module-RVXCook) · [`Source/Programs/RVXCook`](../Source/Programs/RVXCook/)|product|1|0 / 0|—|AssetPipeline, Core|
|[AI](ArchitectureReport.html#module-AI) · [`Source/Runtime/AI`](../Source/Runtime/AI/)|feature|1|0 / 0|Core, Geometry|—|
|[Animation](ArchitectureReport.html#module-Animation) · [`Source/Runtime/Animation`](../Source/Runtime/Animation/)|feature|1|5 / 14|Core|—|
|[AnimationSceneAdapters](ArchitectureReport.html#module-AnimationSceneAdapters) · [`Source/Runtime/AnimationSceneAdapters`](../Source/Runtime/AnimationSceneAdapters/)|adapter|1|4 / 5|Animation, Core, ECS, ResourceRuntime, ResourceSceneAdapters, Scene|—|
|[AssetContracts](ArchitectureReport.html#module-AssetContracts) · [`Source/Runtime/AssetContracts`](../Source/Runtime/AssetContracts/)|contract|1|2 / 14|Core|—|
|[Audio](ArchitectureReport.html#module-Audio) · [`Source/Runtime/Audio`](../Source/Runtime/Audio/)|feature|2|4 / 9|Core, Physics, Scene|—|
|[Core](ArchitectureReport.html#module-Core) · [`Source/Runtime/Core`](../Source/Runtime/Core/)|foundation|2|37 / 44|—|—|
|[ECS](ArchitectureReport.html#module-ECS) · [`Source/Runtime/ECS`](../Source/Runtime/ECS/)|foundation|1|7 / 21|Core|—|
|[Engine](ArchitectureReport.html#module-Engine) · [`Source/Runtime/Engine`](../Source/Runtime/Engine/)|composition|2|3 / 3|AnimationSceneAdapters, Core, HAL, Physics, RHI, Render, RenderContracts, RenderExtraction, ResourceRuntime, ResourceSceneAdapters, RuntimeServices, ShaderContracts, World|Audio, Particle, PhysicsSceneAdapters, Scripting, ShaderRuntime, Terrain, Water|
|[Geometry](ArchitectureReport.html#module-Geometry) · [`Source/Runtime/Geometry`](../Source/Runtime/Geometry/)|foundation|1|6 / 23|Core|—|
|[HAL](ArchitectureReport.html#module-HAL) · [`Source/Runtime/HAL`](../Source/Runtime/HAL/)|platform|1|6 / 26|Core|—|
|[Nature](ArchitectureReport.html#module-Nature) · [`Source/Runtime/Nature`](../Source/Runtime/Nature/)|feature|1|2 / 2|Core, ECS, RenderContracts, Scene|—|
|[Networking](ArchitectureReport.html#module-Networking) · [`Source/Runtime/Networking`](../Source/Runtime/Networking/)|feature|1|0 / 0|Core|—|
|[Particle](ArchitectureReport.html#module-Particle) · [`Source/Runtime/Particle`](../Source/Runtime/Particle/)|feature|1|3 / 4|Core, RenderContracts, ResourceRuntime, Scene|—|
|[Physics](ArchitectureReport.html#module-Physics) · [`Source/Runtime/Physics`](../Source/Runtime/Physics/)|feature|1|6 / 12|Core|—|
|[PhysicsSceneAdapters](ArchitectureReport.html#module-PhysicsSceneAdapters) · [`Source/Runtime/PhysicsSceneAdapters`](../Source/Runtime/PhysicsSceneAdapters/)|adapter|1|2 / 4|ECS, Physics, Scene|—|
|[RHI](ArchitectureReport.html#module-RHI) · [`Source/Runtime/RHI`](../Source/Runtime/RHI/)|platform|1|13 / 23|Core, HAL|—|
|[RHI_BackendFactory](ArchitectureReport.html#module-RHI_BackendFactory) · [`Source/Runtime/RHI_BackendFactory`](../Source/Runtime/RHI_BackendFactory/)|platform|1|3 / 5|RHI|RHI_DX11, RHI_DX12, RHI_OpenGL, RHI_Vulkan|
|[RHI_DX11](ArchitectureReport.html#module-RHI_DX11) · [`Source/Runtime/RHI_DX11`](../Source/Runtime/RHI_DX11/)|backend|1|3 / 6|RHI|—|
|[RHI_DX12](ArchitectureReport.html#module-RHI_DX12) · [`Source/Runtime/RHI_DX12`](../Source/Runtime/RHI_DX12/)|backend|1|3 / 6|RHI|—|
|[RHI_Metal](ArchitectureReport.html#module-RHI_Metal) · [`Source/Runtime/RHI_Metal`](../Source/Runtime/RHI_Metal/)|backend|禁用|—|—|—|
|[RHI_OpenGL](ArchitectureReport.html#module-RHI_OpenGL) · [`Source/Runtime/RHI_OpenGL`](../Source/Runtime/RHI_OpenGL/)|backend|1|3 / 6|Core, RHI|ShaderContracts|
|[RHI_Vulkan](ArchitectureReport.html#module-RHI_Vulkan) · [`Source/Runtime/RHI_Vulkan`](../Source/Runtime/RHI_Vulkan/)|backend|1|3 / 6|RHI|—|
|[Render](ArchitectureReport.html#module-Render) · [`Source/Runtime/Render`](../Source/Runtime/Render/)|render|13|3 / 4|Core, HAL, RHI, RenderContracts, ShaderContracts|RHI_BackendFactory|
|[RenderContracts](ArchitectureReport.html#module-RenderContracts) · [`Source/Runtime/RenderContracts`](../Source/Runtime/RenderContracts/)|contract|1|12 / 24|Core|—|
|[RenderExtraction](ArchitectureReport.html#module-RenderExtraction) · [`Source/Runtime/RenderExtraction`](../Source/Runtime/RenderExtraction/)|adapter|1|2 / 4|Core, ECS, RenderContracts, Scene|—|
|[ResourceRuntime](ArchitectureReport.html#module-ResourceRuntime) · [`Source/Runtime/ResourceRuntime`](../Source/Runtime/ResourceRuntime/)|feature|1|10 / 13|Animation, AssetContracts, Core, Geometry, RenderContracts|ShaderContracts|
|[ResourceSceneAdapters](ArchitectureReport.html#module-ResourceSceneAdapters) · [`Source/Runtime/ResourceSceneAdapters`](../Source/Runtime/ResourceSceneAdapters/)|adapter|1|5 / 6|Core, ECS, Geometry, ResourceRuntime, Scene|—|
|[RuntimeServices](ArchitectureReport.html#module-RuntimeServices) · [`Source/Runtime/RuntimeServices`](../Source/Runtime/RuntimeServices/)|composition|1|4 / 5|Core, HAL|—|
|[Scene](ArchitectureReport.html#module-Scene) · [`Source/Runtime/Scene`](../Source/Runtime/Scene/)|feature|1|13 / 20|Core, ECS, Geometry, RenderContracts|—|
|[Scripting](ArchitectureReport.html#module-Scripting) · [`Source/Runtime/Scripting`](../Source/Runtime/Scripting/)|feature|1|2 / 4|Core, RuntimeServices, Scene|—|
|[ShaderContracts](ArchitectureReport.html#module-ShaderContracts) · [`Source/Runtime/ShaderContracts`](../Source/Runtime/ShaderContracts/)|contract|1|8 / 19|Core, RHI|—|
|[ShaderRuntime](ArchitectureReport.html#module-ShaderRuntime) · [`Source/Runtime/ShaderRuntime`](../Source/Runtime/ShaderRuntime/)|feature|1|2 / 4|ShaderContracts|Core, RHI|
|[Terrain](ArchitectureReport.html#module-Terrain) · [`Source/Runtime/Terrain`](../Source/Runtime/Terrain/)|feature|1|2 / 4|Core, RenderContracts, Scene|—|
|[UI](ArchitectureReport.html#module-UI) · [`Source/Runtime/UI`](../Source/Runtime/UI/)|feature|1|1 / 1|Core, RenderContracts|—|
|[Water](ArchitectureReport.html#module-Water) · [`Source/Runtime/Water`](../Source/Runtime/Water/)|feature|1|3 / 4|Core, RenderContracts, Scene|—|
|[World](ArchitectureReport.html#module-World) · [`Source/Runtime/World`](../Source/Runtime/World/)|composition|1|3 / 4|Core, Physics, ResourceSceneAdapters, Scene|AnimationSceneAdapters|
|[Samples](ArchitectureReport.html#module-Samples) · [`Samples`](../Samples/)|product|21|1 / 1|Core, Engine, Nature, Particle, RHI, Render, ResourceRuntime, ResourceSceneAdapters, RuntimeServices, Scene, World|Animation, AnimationSceneAdapters, AssetImport, EngineDevelopmentComposition, HAL, Physics, RHI_BackendFactory, RHI_DX11, RHI_DX12, RHI_OpenGL, RHI_Vulkan, Water|
|[Tests](ArchitectureReport.html#module-Tests) · [`Tests`](../Tests/)|validation|186|0 / 0|Core, RHI, Render|Animation, AnimationSceneAdapters, AssetContracts, AssetImport, AssetPipeline, Audio, ECS, Engine, EngineDevelopmentComposition, Geometry, HAL, Nature, Particle, Physics, PhysicsSceneAdapters, RHI_BackendFactory, RHI_DX11, RHI_DX12, RHI_OpenGL, RHI_Vulkan, RenderContracts, RenderExtraction, ResourceRuntime, ResourceSceneAdapters, ResourceSource, RuntimeServices, Samples, Scene, Scripting, ShaderCompiler, ShaderContracts, ShaderRuntime, Terrain, UI, Water, World|
