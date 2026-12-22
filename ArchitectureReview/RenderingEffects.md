# RenderVerseX　渲染效果实现与优化评估

[按场景查看 GPU 图表](RenderingEffects.html) · [可勾选的优化清单](RenderingOptimizationChecklist.md) · [渲染框架审核](RenderingFramework.md)

**先按场景分配优化预算。** 若目标是降低电影档 GPU 成本，第一项是客厅的漫反射 GI 与镜面追踪。若目标是改善实时画面，首选街景和车站的反射稳定性、接触遮蔽与透明边缘，以及峡谷的植被运动。M 版 Bistro 静态两个机位在当前存档里均四轮通过，保留其画面和帧时间作为控制组。

本次核对了 21 个效果与功能方向、四个实景、六种配置。重新校验 **42 份隔离 GPU 记录，共 12,600 帧**，另查 M 版 16 轮、4,800 个正常呈现间隔。所有数字均来自已有本机工件。没有修改 shader、C++、渲染默认值或重新运行产品。工作树基于 `5bb6479a` 并含未提交改动，源码核对日期为 2026-12-19。自行构造的优化方向只作为待测假设。

## 1　先做哪一项

|使用目标|第一项受控实验|第二选择|何时停止|
|---|---|---|---|
|客厅 Cinematic|[E01](#e01) 固定曝光、种子与镜头，对比等误差下所需射线数和主追踪耗时|分开漫反射与镜面历史，复核移动重投影|暗部偏差、窗缘漏光、镜面拖尾或移动噪声上升，放弃降采样。|
|Bistro / Northline Realtime|[E02](#e02) 重新量 SSR 命中与合成覆盖，再试无贡献区域早退|[E03](#e03) 量 GTAO 搜索中的重建与重复采样|保留原 IBL、置信度和薄边遮蔽。若普通队列成本没有可重复改善，不切默认。|
|Bistro Forward+|[E04](#e04) 查前向着色和反射附件的真实写入量，独立测深度预通道|[E10](#e10) 按簇测无效灯光和阴影采样|没有带宽或无效采样证据，不压缩材质表达、不改全局灯光策略。|
|Gorge Realtime|[E06](#e06) 分离岩体与植被过绘，检查风、速度和深度的一致性|[E09](#e09) 量级联投影物与软阴影成本|河面当前样本只约 0.117 ms。优先修岸线伪影，暂缓重做整条河流。|
|跨场景运动质量|[E05](#e05) 与 [E07](#e07) 记录 TAA 和透明历史拒绝原因|验证零贡献区域局部化与稳定绑定复用|先解决 [F1](RenderingFramework.md#f1) 和 [F2](RenderingFramework.md#f2) 的凭证和代际问题，避免把状态失配误诊成着色质量问题。|

### 最新核对的普通队列对照

`4F8CC475C148`，DX12 2560×1440、Realtime、Deferred、Direct，RTX 4070 Ti。`tourcpu-m-{hero,street,tour,serial}-bench`，每组四轮，预热 60 Tick 后取 61–360。按相邻原生 Present 返回间隔计算，逐轮同时要求平均 ≥60 FPS 且 P95 ≤16.67 ms。

|M 版测量|合并 FPS|最差轮 P95 ms|GPU 终端均值范围 ms|逐轮通过|
|---|---|---|---|---|
|静态 Hero|70.675|15.7084|7.421–7.506|4/4|
|静态 Street|79.993|14.9513|7.271–7.554|4/4|
|漫游 · 提前准备|74.651|14.8001|7.407–7.761|4/4|
|漫游 · 串行|63.845|17.5138|7.021–7.169|2/4|

M 版两个静态机位与提前准备漫游各通过 4/4 轮，串行只通过 2/4 轮。这些结论仅覆盖指定窗口。L 版的延长漫游、I/J 版本的线程对照和下面的逐 Pass 数据，各自绑定其程序和测量窗口。不能据此宣称当前完整漫游、其他后端或其他场景都达标。

## 2　GPU 成本地图

每格为 **每帧均值 / P95，单位 ms**。同一帧内先累加属于该组的实际 Pass，再计算 300 帧分布，重复执行的 mip 和图集页已合并。横线表示没有该组独立的执行记录。P95 不能跨组直接加总。

|GPU 工作 / ms|Bistro 延迟|Bistro 前向+|Northline|峡谷|客厅实时|客厅电影|
|---|---|---|---|---|---|---|
|SSR 与探针合成|6.611 / 7.143|5.175 / 6.079|1.820 / 1.836|—|1.492 / 1.735|—|
|GI 与镜面光追链|—|—|—|—|—|32.300 / 33.062|
|GTAO 五段|3.210 / 3.461|3.938 / 4.632|1.075 / 1.351|1.131 / 1.377|1.056 / 1.312|0.880 / 0.929|
|不透明表面与深度|1.992 / 2.102|7.720 / 9.509|0.619 / 0.881|2.440 / 2.846|0.302 / 0.303|0.315 / 0.334|
|独立延迟光照|1.416 / 1.521|—|0.665 / 0.929|0.571 / 0.598|0.480 / 0.487|0.355 / 0.422|
|方向与局部阴影写入|1.785 / 1.930|1.484 / 1.785|0.146 / 0.147|1.083 / 1.428|—|—|
|相机与物体速度|0.061 / 0.066|0.063 / 0.066|0.025 / 0.028|0.361 / 0.395|0.024 / 0.026|0.026 / 0.035|
|不透明与最终时域解析|1.277 / 1.436|1.354 / 1.663|0.477 / 0.521|0.538 / 0.584|0.494 / 0.551|0.480 / 0.496|
|透明与透射深度|1.263 / 1.363|1.030 / 1.288|0.696 / 0.733|—|0.233 / 0.264|0.229 / 0.233|
|共享颜色与深度快照|0.184 / 0.211|0.213 / 0.276|0.074 / 0.093|0.095 / 0.128|0.078 / 0.091|0.076 / 0.079|
|体积光与雾|—|—|—|0.509 / 0.683|—|—|
|河面|—|—|—|0.117 / 0.123|—|—|
|Bloom|—|—|—|0.113 / 0.134|—|—|
|曝光、映射与调色|0.231 / 0.260|0.248 / 0.304|0.082 / 0.108|0.079 / 0.095|0.085 / 0.112|0.062 / 0.063|
|天空与初始化|0.037 / 0.040|0.057 / 0.043|0.021 / 0.023|0.025 / 0.033|0.024 / 0.025|0.019 / 0.020|
|**图形队列终端**|18.076 / 19.369|21.288 / 24.888|5.705 / 5.997|7.066 / 7.612|4.272 / 4.520|34.745 / 35.559|

- 该矩阵来自 `F23907A1B0C6`、shader 清单 `91A24029A264` 的 `perf-pass03-*`，DX12、High、Direct、原生 2K、固定 Hero，单配置单次 300 帧。Bistro 与峡谷取 Tick 85–384，车站与客厅取 181–480。前三个场景和客厅实时档为 Realtime，客厅电影档为 Cinematic。Bistro 前向列为 Forward+，其余均为 Deferred。
- `GraphicsOnly` 时间戳覆盖被测图形命令。图形队列终端从前置命令到终端结束，不含 CPU 和 Present。它不等于正常多队列关键路径，更不能倒数换算日常 FPS。优先级需要在当前程序重新测量后确认。
- **前向与延迟不能按同名列直接判胜负。** Bistro 前向表面组 7.720 ms 含约 0.331 ms 预通道与 7.390 ms 的 ForwardSurfaceDataPass，后者已经着色。延迟表面 1.992 ms，另有独立光照 1.416 ms。阴影列只计写深度，接收采样分散在光照与材质中。CPU 建簇、排序和上传也需单独测量。
- **客厅两档切换了多项效果。** 电影档同时改变漫反射与镜面路径，且没有独立 SSR 组。不能把两列终端时间相减后当作纯漫反射 GI 增量。峡谷实时档没有全局 SSR 记录，RiverSurface 内部仍可独立做屏幕反射。
- 本表的“时域解析”包含不透明场景与最终颜色两道不同用途。GTAO、GI 与透明各自的时域处理保留在各组。共享颜色与深度副本单独列出，不能把所有成本都记给玻璃或水面。

## 3　哪些优化已经有成对证据

程序 `0868EAAA0D41`，同样为 2K DX12、固定机位、隔离图形队列。每项 4 对，AB、BA、AB、BA，每个进程 300 帧。下表差值为每对 B 均值减 A 均值后取中位数，负值更快。历史启动顺序来自旧日志时窗估算，不能证明机器完全独占。

|实验|区间|A 均值|B 均值|B−A 配对差中位数|B 更快|
|---|---|---|---|---|---|
|客厅 GI|RayTracedDiffuseGI|30.828|23.794|-7.108|4/4|
|客厅 GI|图形队列终端|34.563|27.555|-7.077|4/4|
|Bistro SSR|SSRProbeIBLResolve|2.995|2.579|-0.417|4/4|
|Bistro SSR|SSRHiZTrace|2.301|2.306|+0.005|2/4|
|Bistro SSR|图形队列终端|15.085|14.690|-0.398|4/4|
|Bistro 延迟 AO|GTAOBilateralHorizontal|0.379|0.318|-0.066|4/4|
|Bistro 延迟 AO|GTAOBilateralVertical|0.377|0.315|-0.066|4/4|
|Bistro 延迟 AO|GTAOHorizonSearch|1.605|1.633|+0.008|1/4|
|Bistro 延迟 AO|图形队列终端|14.986|15.057|-0.080|3/4|
|Bistro 前向+ AO|GTAOBilateralHorizontal|0.880|0.810|-0.071|4/4|
|Bistro 前向+ AO|GTAOBilateralVertical|0.881|0.813|-0.069|4/4|
|Bistro 前向+ AO|GTAOHorizonSearch|1.477|1.448|-0.030|2/4|
|Bistro 前向+ AO|图形队列终端|19.426|18.997|-0.442|3/4|

**判断与限制**

1. 客厅 `RayTracedDiffuseGI` 还包含选中的镜面光追。主追踪平均降低约 **22.8%**，终端时间四对均改善。已做载荷收缩、索引读取等工作，下一轮看采样效率，不重复把已做的优化计入预期。
2. Bistro `SSRProbeIBLResolve` 平均降低约 **13.9%**，四对均更快。`SSRHiZTrace` 只两对更快，不能宣称追踪提速。现有优化涉及邻域范围和重复读取，未命中邻居对分母仍有贡献。
3. GTAO 两轴双边合计均值，Deferred 约 0.755 → 0.634 ms，Forward+ 约 1.761 → 1.623 ms。四对的两个滤波方向都更快，但 Deferred 终端均值为 14.986 → 15.057 ms，单对回退影响均值。当前 `GTAO.hlsl` 与本机 `experiments/ao-source` 中同名候选的文件哈希一致，不能再将按半径缩小遍历视为新方案。
4. `light2` 每条管线只有一对，试验同时涉及 DefaultLit、DeferredLighting 与 GTAO，见 [工作记录](../feature_list.json#L22538)。前向表面均值 7.003 → 6.912 ms，但 P95 7.321 → 7.454 ms。独立延迟光照均值 1.226 → 1.235 ms。它不能证明提前光源剔除单独有效。
5. 两组 GI / SSR 实验的 shader 清单为 `91A24029A264 → 66662F6D6960`，AO 为 `66662F6D6960 → 4B865EC66721`。M 版普通运行使用 `1F4AEA3CE985`。不叠加各实验节省量，也不把 GPU 结果当作图像验收。

### 已有画质数据如何影响决策

[客厅四种子噪声记录](../build/win_x64_release/RealScene/seed-comparison.json) 的固定曝光为 EV100 1.0，Tick 120。环境多重重要性采样让地板反射区噪声 RMS 降低 0.289%，窗框区域却增加 0.258%。剔除 9457 后，地板的降噪方向也会翻转。这是包含时空滤波和 RGB8 量化的显示结果，来自独立画质研究。保留可选对照，下一步比较等误差下的射线成本。

## 4　逐场景观察位置

下列四张图是既有 DX12 Cinematic 预览，程序 `CDEB7262152C`。已按 `RealScene/Previews/previews.json` 核对 PNG 哈希。仅用于定位观察区域。它们与计时帧来源不同，静帧也不支持判断拖影、闪烁或历史稳定性。

|Cinematic 存档预览|建议观察位置|
|---|---|
|[Bistro · Tick 24](../build/win_x64_release/RealScene/Previews/bistro-showcase.png)|看橱窗内外的亮度、细栏杆和踏板车金属漆。移动时观察招牌附近的透明稳定性和街灯反射断边。|
|[Northline · Tick 120](../build/win_x64_release/RealScene/Previews/roadside-station.png)|车头高光、挡风玻璃与车轮接地集中在同一镜头，适合检查清漆、探针回退、透明排序与遮蔽光晕。|
|[雨后峡谷 · Tick 24](../build/win_x64_release/RealScene/Previews/rainfall-gorge.png)|树冠透光、山脊薄雾及河石交界同框。先观察叶片运动与轮廓，再看岸线折射和泡沫宽度。|
|[客厅 · Tick 120](../build/win_x64_release/RealScene/Previews/authored-living-room.png)|明窗与暗墙的反差适合检查间接光漏光。固定曝光比较桌脚、地板、镜面和沙发暗部，再看镜头移动后噪声恢复。|

## 5　逐效果评估索引

P1 为优先复测或画质风险，P2 为定向评估，P3 为暂缓或独立能力建设。成本按修改范围、跨帧寿命、额外资源和验证面估计。历史计时指有对应 GPU 区间，部分或共享计时不能单独归因，源码路径表示本批样本不足以证明该项的独立性能，未接入项不列预期加速。

|编号|方向|下一步优先级|成本|证据|
|---|---|---|---|---|
|[E01](#e01)|客厅漫反射 GI 与镜面光追|P1|高|历史计时|
|[E02](#e02)|Hi-Z SSR 与探针合成|P1|中|历史计时|
|[E03](#e03)|GTAO 环境遮蔽|P1|中|历史计时|
|[E04](#e04)|PBR、GBuffer 与 Forward+|P1|中|共享计时|
|[E05](#e05)|TAA、FXAA 与运动矢量|P1|中|历史计时|
|[E06](#e06)|峡谷植被风、地形与 LOD|P1|中|共享计时|
|[E07](#e07)|透明网格、WBOIT 和薄透射|P1|中|历史计时|
|[E08](#e08)|局部阴影图集|P2|中|历史计时|
|[E09](#e09)|方向光级联阴影与软阴影|P2|中|历史计时|
|[E10](#e10)|簇光照与局部光源采样|P2|低|共享计时|
|[E11](#e11)|局部反射探针与全局 IBL|P2|中|共享计时|
|[E12](#e12)|烘焙局部辐照度与天空|P2|低|共享计时|
|[E13](#e13)|Hybrid 光追反射|P2|高|源码路径|
|[E14](#e14)|光追方向阴影|P2|高|源码路径|
|[E15](#e15)|Froxel 体积光与雾|P2|中|历史计时|
|[E16](#e16)|Gerstner 水面与峡谷河流|P2|中|部分计时|
|[E17](#e17)|火焰、烟雾与热扭曲|P2|中|源码路径|
|[E18](#e18)|Bloom 与高亮保真|P3|低|历史计时|
|[E19](#e19)|曝光、色调映射与调色|P3|低|共享计时|
|[E20](#e20)|Toon 与屏幕空间描边|P3|中|源码路径|
|[E21](#e21)|贴花、景深、运动模糊与大气 LUT|P3|高|未接入|

<a id="e01"></a>
### E01　客厅漫反射 GI 与镜面光追

**P1 · 成本高 · 历史计时**　[交互细节](RenderingEffects.html#E01)

**当前实现**　客厅 Cinematic 走全分辨率 4 spp，最多两次漫反弹，薄透射直通。默认在同一积分器求镜面层，另有纯辐照度加 SSR 的模式。两轮空间降噪后进入专用历史。相机变化时，纯辐照度允许重投影，带视角相关镜面的历史会重置。

**优先实验**　旧电影档 GI 相关组 32.300 ms，其中主追踪 30.883 ms。另一程序的载荷和材质优化已让主追踪降至 23.794 ms。优先比较等画质所需射线数，保留四种子参考。环境 MIS 已有地板噪声 RMS 降 0.289% 而窗框升 0.258% 的混合结果，保持可选作对照。

**代价与备选**　备选为分离漫反射与镜面历史，分别判定遮挡和重置。这会增加历史纹理、去噪与失败恢复逻辑。若只在静止时收益明显，暂缓降采样。

**画质验收**　固定曝光，以 2603、9457、17389、42131 配对。比窗框亮暗边、沙发背部、地板反光与桌脚接触区的误差和噪声，另看移动、遮挡解除与切镜。明确请求光追时必须有真实执行凭证。

[`AuthoredLivingRoomSample.cpp:72–88`](../Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp#L72) · [`RayTracedDiffuseGI.hlsl:328–371`](../Source/Runtime/Render/Shaders/RayTracing/RayTracedDiffuseGI.hlsl#L328) · [`DiffuseGI.cpp:343–350`](../Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp#L343) · [`DiffuseGIHistory.cpp:28–53`](../Source/Runtime/Render/Private/Features/DiffuseGIHistory.cpp#L28)

<a id="e02"></a>
### E02　Hi-Z SSR 与探针合成

**P1 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E02)

**当前实现**　High 使用半分辨率追踪，最多 64 步和 6 次细化。低、中、超高档在当前代码均为全分辨率。合成按深度、法线、粗糙度和 base/coat 层引导，替换选中层的 IBL。没有独立 SSR 时域历史。

**优先实验**　旧 Bistro Deferred 整组 6.611 ms，含合成 3.662、追踪 2.799 和深度层级。邻域优化已经做过。下一步统计无接收面、整窗无命中、有效命中三种覆盖率，先排除能证明没有贡献的整块追踪或滤波。

**代价与备选**　无命中仍须评估本地探针与全局 IBL。不能逐点删掉参与置信度分母的 miss。分块掩码和额外调度有开销，若空块占比低，保留当前路径。

**画质验收**　Bistro 橱窗与路灯、Northline 车漆清漆层、客厅地板。比较屏幕边缘、掠角、薄物与相机平移；等价早退要求输出与有效反射路由一致，追踪和合成单独计时。

[`SSR.cpp:453–476`](../Source/Runtime/Render/Private/PostProcess/SSR.cpp#L453) · [`SSR.cpp:605–616`](../Source/Runtime/Render/Private/PostProcess/SSR.cpp#L605) · [`HiZScreenSpaceReflection.hlsl:739–777`](../Source/Runtime/Render/Shaders/Reflection/HiZScreenSpaceReflection.hlsl#L739) · [`HiZScreenSpaceReflection.hlsl:926–951`](../Source/Runtime/Render/Shaders/Reflection/HiZScreenSpaceReflection.hlsl#L926)

<a id="e03"></a>
### E03　GTAO 环境遮蔽

**P1 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E03)

**当前实现**　当前是全分辨率图形路径。表面准备、水平线搜索、横纵双边和时域解析共五段。Deferred 读取 GBuffer 法线，Forward+ 依赖深度并重建法线。可见度供间接光和镜面遮蔽使用。

**优先实验**　旧 Bistro Deferred 整组 3.210 ms，水平线搜索约 1.915 ms。双边按真实半径遍历已经在源码中。先保持半径、方向和步数，统计重复深度读取与位置重建，试验共享引导数据或预存线性深度。

**代价与备选**　若新增线性深度，必须保留当前设备深度和历史深度，背景判断与逆投影依赖它们。独立引导图增加读写和显存。另一个候选是半分辨率搜索加保边重建，要单独评估细物体漏遮蔽。当前没有可直接切换的独立 SSAO 或 GPU Compute AO 路径证据。

**画质验收**　桌椅脚、栏杆、车轮、植被接地和前景揭露。观察薄边光晕、半径漂移、拖影与静态噪声。分开测 Forward+ 深度代价、五段总和与普通呈现 P95。

[`AmbientOcclusionFeatureAdapter.cpp:204–222`](../Source/Runtime/Render/Private/Features/AmbientOcclusionFeatureAdapter.cpp#L204) · [`GroundTruthAmbientOcclusion.cpp:784–798`](../Source/Runtime/Render/Private/Lighting/GroundTruthAmbientOcclusion.cpp#L784) · [`GTAO.hlsl:278–305`](../Source/Runtime/Render/Shaders/Lighting/GTAO.hlsl#L278) · [`GTAO.hlsl:313–337`](../Source/Runtime/Render/Shaders/Lighting/GTAO.hlsl#L313) · [`GTAO.hlsl:403–417`](../Source/Runtime/Render/Shaders/Lighting/GTAO.hlsl#L403)

<a id="e04"></a>
### E04　PBR、GBuffer 与 Forward+

**P1 · 成本中 · 共享计时**　[交互细节](RenderingEffects.html#E04)

**当前实现**　主前向路径走 DefaultLit。标准材质使用 GGX 与分层清漆响应。Deferred 先写表面属性再做光照，特殊不透明与透明另走前向。ForwardSurfaceDataPass 内已经包含光照工作，不能直接对比纯 GBuffer。

**优先实验**　旧 Bistro Forward+ 表面组 7.720 ms，单独 ForwardSurfaceDataPass 7.390 ms。峡谷 Deferred 表面组 2.440 ms。先核对各附件消费者和屏幕覆盖率，测量实际带宽、过绘、材质分支与像素着色成本。

**代价与备选**　优先裁掉确实无消费者的输出；若硬件计数表明确实受带宽限制，再试紧凑法线编码。布局变化会影响所有 shader 排列、反射输入和跨后端格式，必须保留旧布局对照。

**画质验收**　相同机位检查金属、木材、玻璃边缘、叶片、车漆高光和粗糙度梯度；同时核对法线、材质 ID、清漆、深度及镜面抗锯齿。报告显存峰值和写入量。

[`PipelineCache.cpp:921–928`](../Source/Runtime/Render/Private/PipelineCache.cpp#L921) · [`BRDF.hlsli:264–280`](../Source/Runtime/Render/Shaders/Include/BRDF.hlsli#L264) · [`DeferredLightingPass.cpp:657–671`](../Source/Runtime/Render/Private/Passes/DeferredLightingPass.cpp#L657) · [`OpaquePass.cpp:2063–2074`](../Source/Runtime/Render/Private/Passes/OpaquePass.cpp#L2063)

<a id="e05"></a>
### E05　TAA、FXAA 与运动矢量

**P1 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E05)

**当前实现**　帧结构默认 FXAA，展示场景通常显式选 TAA。FXAA 在色调映射之后执行。TAA 在 HDR 域结合速度、深度拒绝、反应遮罩和邻域约束。用于后续历史的输出不应受显示锐化污染。

**优先实验**　旧 Bistro 不透明时域解析与最终 TAA 合计 1.277 ms，未计速度、透明解析或 GI 历史。先分别统计历史拒绝原因、速度覆盖和重投影失败，排查重复全屏读取。先守住 F1、F2 的呈现和表面身份。

**代价与备选**　身份、采样域与消费者相同时才评估共用输入，不能直接合并两次解析。若降低历史精度，要量化高亮细节与暗部误差。FXAA 可独立评估低成本档。

**画质验收**　静止窗格九帧、移动中细树枝、镜面高光、蒙皮和切镜。比较逐帧亮度跳变、拖尾长度、透明边缘速度与遮挡解除。未呈现、分辨率变化和资源重载均需单测。

[`SampleShowcase.cpp:264–277`](../Samples/Common/Private/SampleShowcase.cpp#L264) · [`RenderFrameTypes.h:553–576`](../Source/Runtime/RenderContracts/Include/RenderContracts/RenderFrameTypes.h#L553) · [`TAA.cpp:495–502`](../Source/Runtime/Render/Private/PostProcess/TAA.cpp#L495) · [`TAA.hlsl:294–313`](../Source/Runtime/Render/Shaders/PostProcess/TAA.hlsl#L294) · [`ObjectVelocity.hlsl:185–211`](../Source/Runtime/Render/Shaders/ObjectVelocity.hlsl#L185)

<a id="e06"></a>
### E06　峡谷植被风、地形与 LOD

**P1 · 成本中 · 共享计时**　[交互细节](RenderingEffects.html#E06)

**当前实现**　峡谷由 Nature 提供烘焙地形块、植被和河道。地形 64 块、三档 LOD，独立于尚未完整接入的通用 Terrain。颜色、深度与速度共享风动，上一帧风依据真实呈现。当前植被路径保持 Direct。

**优先实验**　旧 Gorge 表面组 2.440 ms 还包含岩体和其他几何，不能全部算给树。ObjectVelocityPass 约 0.332 ms。先按材质量树冠覆盖、丢弃率与风动速度，再测按稳定空间簇做保守剔除。

**代价与备选**　交叉树冠、远景树冠和绑定复用已有实现。先复核驻留成本。备选为风动批次复用，但必须有上一帧身份、保守形变包围和完整阴影投影物，不能直接启用通用实例化。

**画质验收**　Forest、Vista、Shore 和移动路线比较树冠透空、亮天黑边、LOD 跨越、投影轮廓及前后帧速度，统计可见三角形、片元覆盖与峰值显存。

[`RainfallGorgeSample.cpp:300–323`](../Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp#L300) · [`SceneRenderer.cpp:2122–2156`](../Source/Runtime/Render/Private/Renderer/SceneRenderer.cpp#L2122) · [`ObjectVelocity.hlsl:185–211`](../Source/Runtime/Render/Shaders/ObjectVelocity.hlsl#L185) · [`NatureWind.hlsli:1–24`](../Source/Runtime/Render/Shaders/Include/NatureWind.hlsli#L1)

<a id="e07"></a>
### E07　透明网格、WBOIT 和薄透射

**P1 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E07)

**当前实现**　常规 Alpha 与预乘材质可用加权混合，薄透射单独排序，加色另行处理。折射取不透明 HDR 金字塔，按厚度、折射率与深度检测拒绝前景，不提供任意多层玻璃互相折射。

**优先实验**　旧 Bistro 透明组约 1.263 ms，含透射深度金字塔、候选、透明时域与合成，未重复计共享颜色副本。先在相同镜头分离排序、绑定与实际覆盖率，复用只读材质绑定，仍按当前视图排序。

**代价与备选**　当透明覆盖稀疏时，可联合网格和粒子生成保守处理范围。需把位移、滤波边缘、历史与清屏算进去。覆盖密集时退回现有全屏路径。

**画质验收**　橱窗、玻璃杯、细栏杆和重叠烟雾。九帧静止与移动均查亮点跳变、漏色、错误遮挡、深度与反应遮罩。保留排序和 WBOIT 两条路径的对照。

[`TranslucencyFramePlan.cpp:137–153`](../Source/Runtime/Render/Private/Translucency/TranslucencyFramePlan.cpp#L137) · [`DefaultLit.hlsl:1434–1460`](../Source/Runtime/Render/Shaders/DefaultLit.hlsl#L1434) · [`TranslucencyFeatureAdapter.cpp:916–938`](../Source/Runtime/Render/Private/Features/TranslucencyFeatureAdapter.cpp#L916) · [`TranslucencyFeatureAdapter.cpp:1075–1091`](../Source/Runtime/Render/Private/Features/TranslucencyFeatureAdapter.cpp#L1075)

<a id="e08"></a>
### E08　局部阴影图集

**P2 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E08)

**当前实现**　High 的 D32 图集配置为 1024²、32 页，点光源六面，聚光灯一页。溢出时保持直接光照并按规则退化。现有帧内图集与 CPU 计划复用没有提供跨帧静态深度页缓存。

**优先实验**　旧 Bistro 三张局部页合计 0.460 ms。先统计每页可复用率和更新原因，优先静止聚光灯。只有实际可回收的时间足够时，才引入按完成点管理的持久页。

**代价与备选**　若整组 32 页按 4 字节深度常驻，逻辑容量约 128 MiB，不能当成新增显存实测。若持久化代价过高，可先复用投影物筛选结果。不要以漏画动态投影物换命中率。

**画质验收**　移动灯、投影物进入离开、风动、蒙皮、Alpha 裁剪、图集重排、纹理换代和设备恢复必须失效。观察接缝与旧影残留，旧页仅在 GPU 完成后复用。

[`LightingFrameOwner.cpp:34–74`](../Source/Runtime/Render/Private/Renderer/LightingFrameOwner.cpp#L34) · [`LocalShadowPass.cpp:175–211`](../Source/Runtime/Render/Private/Passes/LocalShadowPass.cpp#L175) · [`ShadowPass.cpp:2281–2300`](../Source/Runtime/Render/Private/Passes/ShadowPass.cpp#L2281) · [`LocalShadow.hlsli:1–20`](../Source/Runtime/Render/Shaders/Include/LocalShadow.hlsli#L1)

<a id="e09"></a>
### E09　方向光级联阴影与软阴影

**P2 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E09)

**当前实现**　每级执行深度绘制。接收端有 PCF 与可选接触硬化，级联过渡可能同时采两级。已有投影侧面剔除，镜头外仍可能投影进画面。

**优先实验**　旧方向阴影 Pass 在 Bistro 为 1.325 ms、峡谷为 1.083 ms。接收端滤波成本落在光照或材质 Pass。分开计级联投影物、绘制数与接收采样，再测静态投影范围和过渡带。

**代价与备选**　备选为按稳定级联缓存静态层。动态相机、蒙皮、远处植被和太阳方向都会让缓存失效；若只在静止时有效，优先提高每级筛选精度。

**画质验收**　沿级联边缘慢移、低角度阳光、离屏树木投影和栏杆细影。检查阴影抖动、脱离、漏影、软硬交界与相机快速旋转。

[`ShadowPass.cpp:2133–2149`](../Source/Runtime/Render/Private/Passes/ShadowPass.cpp#L2133) · [`ShadowPass.cpp:2174–2200`](../Source/Runtime/Render/Private/Passes/ShadowPass.cpp#L2174) · [`DirectionalShadow.hlsli:118–145`](../Source/Runtime/Render/Shaders/Include/DirectionalShadow.hlsli#L118) · [`RainfallGorgeSample.cpp:241–251`](../Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp#L241)

<a id="e10"></a>
### E10　簇光照与局部光源采样

**P2 · 成本低 · 共享计时**　[交互细节](RenderingEffects.html#E10)

**当前实现**　CPU 将灯分到视锥簇，点灯与聚光灯都有球体粗筛，列表有容量约束。PBR 路径中存在先求阴影参数再在光照函数排除距离或光锥的表达式。实际采样量仍取决于编译结果。

**优先实验**　提前排除已做过一对 light2 原型，结果不一致。先在高密窄锥场景测每簇灯数、有效像素、无效阴影访问、溢出及 CPU 建表时间，再决定优化点。

**代价与备选**　备选是球体粗筛后再加保守锥体测试，或通过投影限制候选簇区间。更精细的判断也会增加准备成本。不得截断光源列表来制造性能收益。

**画质验收**　移动聚光灯跨簇边界、临界距离、透明表面和体积雾同时验证。比较 Forward+ 与 Deferred 的独立结果，检查漏灯、灯光跳变和额外分支开销。

[`ClusteredLighting.cpp:591–633`](../Source/Runtime/Render/Private/Lighting/ClusteredLighting.cpp#L591) · [`ClusteredLighting.cpp:663–673`](../Source/Runtime/Render/Private/Lighting/ClusteredLighting.cpp#L663) · [`DeferredLighting.hlsl:217–259`](../Source/Runtime/Render/Shaders/DeferredLighting.hlsl#L217) · [`Lighting.hlsli:136–156`](../Source/Runtime/Render/Shaders/Include/Lighting.hlsli#L136)

<a id="e11"></a>
### E11　局部反射探针与全局 IBL

**P2 · 成本中 · 共享计时**　[交互细节](RenderingEffects.html#E11)

**当前实现**　全局镜面用预滤环境与 BRDF LUT。局部使用烘焙或自定义立方体贴图，限制候选槽位，最高有效优先级组内混合，盒体可做视差校正。实时捕获路径未接入。

**优先实验**　SSRProbeIBLResolve 同时承担接收判断、屏幕反射与环境合成，不能把它全部计作探针开销。先量每像素有效探针数、局部命中面积、全局回退比率。

**代价与备选**　重叠探针密集时才考虑按屏幕块生成保守候选列表。已很稀疏时表构建、存储和切换可能更贵。保留优先级与平滑过渡。

**画质验收**　用车漆、平面地板和跨房间移动镜头检查探针交界，加入缺贴图、盒外和粗糙度扫掠。远离有效局部体积时必须保留全局环境响应。

[`ReflectionFramePlan.cpp:140–151`](../Source/Runtime/Render/Private/Reflection/ReflectionFramePlan.cpp#L140) · [`ReflectionFramePlan.cpp:785–803`](../Source/Runtime/Render/Private/Reflection/ReflectionFramePlan.cpp#L785) · [`HiZScreenSpaceReflection.hlsl:851–903`](../Source/Runtime/Render/Shaders/Reflection/HiZScreenSpaceReflection.hlsl#L851) · [`HiZScreenSpaceReflection.hlsl:926–951`](../Source/Runtime/Render/Shaders/Reflection/HiZScreenSpaceReflection.hlsl#L926)

<a id="e12"></a>
### E12　烘焙局部辐照度与天空

**P2 · 成本低 · 共享计时**　[交互细节](RenderingEffects.html#E12)

**当前实现**　客厅实时延迟路径可启用 V3 六轴烘焙辐照度场。最多八邻居用距离矩压制穿墙漏光，体积边界向全局淡出。天空支持渐变或立方体图。低频辐照度与镜面探针用途不同。

**优先实验**　旧客厅 DeferredLightingPass 整体约 0.480 ms，并未单独计辐照度。先隔离纹理读取成本。若确有热点，把 atlas 头和体积边界随同代资源封存在常量中，让体积外像素早退。

**代价与备选**　另一方向是降低更新频率或引入动态缓存，适用条件是动态光照误差已成为主要问题。静态场不应为了优化改成每帧更新的昂贵通道。

**画质验收**　固定曝光比较窗沿、靠墙家具、墙角漏光和体积内外交界。纹理重载时头信息与数据必须同代。天空贴图和程序化天空分别检查。

[`LocalIrradiance.hlsli:7–66`](../Source/Runtime/Render/Shaders/Include/LocalIrradiance.hlsli#L7) · [`DeferredLighting.hlsl:458–517`](../Source/Runtime/Render/Shaders/DeferredLighting.hlsl#L458) · [`AuthoredLivingRoomSample.cpp:71–80`](../Samples/RenderVerseSamples/Scenes/AuthoredLivingRoomSample.cpp#L71) · [`Skybox.hlsl:39–55`](../Source/Runtime/Render/Shaders/Skybox.hlsl#L39)

<a id="e13"></a>
### E13　Hybrid 光追反射

**P2 · 成本高 · 源码路径**　[交互细节](RenderingEffects.html#E13)

**当前实现**　普通 Hybrid 反射用半分辨率随机射线、命中与距离置信度、引导历史和空间降噪。命中着色近似材质与发光，按置信度合成 HDR。当前生产 Hybrid 对光追阴影与反射有严格启用条件。

**优先实验**　不要拿客厅 RayTracedDiffuseGI 时间当作普通 RT 反射时间。先捕获镜面材质引导、射线命中率、环境回退与合成前后能量，检查是否保住真实的分层镜面响应。

**代价与备选**　在可明确区分选中反射层与环境项后，再比较 SSR 低置信像素补光追的混合路径。该方案需要额外掩码与跨边缘稳定性，不能绕过强制 RT 的执行要求。

**画质验收**　屏外亮物、粗糙度变化、清漆与金属、快速显露和曝光变化。核对历史拒绝、命中遮罩、运动与静止分别的误差，独立验证 DX12 和 Vulkan。

[`SceneRenderer.cpp:8154–8208`](../Source/Runtime/Render/Private/Renderer/SceneRenderer.cpp#L8154) · [`RayTracedReflection.hlsl:471–486`](../Source/Runtime/Render/Shaders/RayTracing/RayTracedReflection.hlsl#L471) · [`RayTracedReflection.hlsl:870–902`](../Source/Runtime/Render/Shaders/RayTracing/RayTracedReflection.hlsl#L870) · [`RayTracedReflectionDenoise.hlsl:72–98`](../Source/Runtime/Render/Shaders/PostProcess/RayTracedReflectionDenoise.hlsl#L72) · [`RayTracingPipelines.cpp:980–985`](../Source/Runtime/Render/Private/Pipelines/RayTracingPipelines.cpp#L980)

<a id="e14"></a>
### E14　光追方向阴影

**P2 · 成本高 · 源码路径**　[交互细节](RenderingEffects.html#E14)

**当前实现**　方向光通过射线生成阴影遮罩，含透明裁剪 any-hit 与时域稳定处理。Forward 有相应消费，当前 Deferred 主光照明确不消费这张 RT 遮罩。客厅启用 RTGI 不等于启用 RT 阴影。

**优先实验**　独立量射线总数、有效接收面、遮罩遍历和历史拒绝。优先试验跳过无效接收区域，不能按整帧 RT 时间估算此项收益。

**代价与备选**　若需要低分辨率重建，保留全分辨率细轮廓对照，计掩码、重建、历史和额外材质访问。先满足明确启用条件，不能把无执行当加速。

**画质验收**　栅栏、树叶、移动遮挡物与斜射光下核对细影、漏影、噪点和历史残留。验证受支持配方真正绑定遮罩，以及不支持配方明确拒绝的行为。

[`RayTracedShadow.hlsl:446–476`](../Source/Runtime/Render/Shaders/RayTracing/RayTracedShadow.hlsl#L446) · [`DeferredLightingPass.cpp:1162–1169`](../Source/Runtime/Render/Private/Passes/DeferredLightingPass.cpp#L1162) · [`DefaultLit.hlsl:763–775`](../Source/Runtime/Render/Shaders/DefaultLit.hlsl#L763)

<a id="e15"></a>
### E15　Froxel 体积光与雾

**P2 · 成本中 · 历史计时**　[交互细节](RenderingEffects.html#E15)

**当前实现**　峡谷有介质注入、沿 Z 积分、历史解析、背景合成四个阶段，透明物也可读取体积数据。方向阴影用较简化的第一级采样，需留意远处光束边界。

**优先实验**　旧峡谷四段共 0.509 ms，历史解析和合成约 0.169、0.143 ms。先核对远处遮挡、历史拒绝和合成带宽。仅当移动中有可重复问题时调整采样和重投影。

**代价与备选**　可尝试空区域跳过或随视距调整网格。引入列表和分支之前先量占用率，不能直接降低全局网格密度。体积纹理和历史缓存要计入峰值。

**画质验收**　山脊对天、岩石逆光、河面穿雾、相机飞行与切镜。观察光束断层、漂浮、远处漏光、透明重复衰减与历史污染。

[`FroxelVolumetricLighting.cpp:843–863`](../Source/Runtime/Render/Private/Lighting/FroxelVolumetricLighting.cpp#L843) · [`FroxelVolumetricLighting.hlsl:139–163`](../Source/Runtime/Render/Shaders/Volumetric/FroxelVolumetricLighting.hlsl#L139) · [`RainfallGorgeSample.cpp:254–273`](../Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp#L254)

<a id="e16"></a>
### E16　Gerstner 水面与峡谷河流

**P2 · 成本中 · 部分计时**　[交互细节](RenderingEffects.html#E16)

**当前实现**　通用水面用 Gerstner 波、厚度吸收、折射、泡沫和反应遮罩，Fresnel 反射采用颜色近似。Nature 河带有独立屏幕射线和天空回退，非通用水面的同一个 Pass。

**优先实验**　旧 Gorge 的 RiverSurface 仅 0.117 ms。先让通用水面对偏移后的折射位置复核前景深度，检查近岸漏色。Forward 与 Deferred 可以共用水面输入校验，插入时点仍由各自配方决定。

**代价与备选**　河道另测掠角和未命中区域。只有追踪占主要成本才考虑层级加速。通用水面新增反射采样会增加带宽及历史需求。水面关闭时保留玻璃和粒子用的深度。

**画质验收**　用 Shore 与 Cascade 绕岩、斜视岸线和水下前景。检查折射跨前景、倒影断裂、泡沫宽度、透明遮挡和波峰拖尾。河面数据不可用于估算通用水面。

[`WaterSurface.hlsl:167–205`](../Source/Runtime/Render/Shaders/Water/WaterSurface.hlsl#L167) · [`River.hlsl:200–244`](../Source/Runtime/Render/Shaders/Nature/River.hlsl#L200) · [`River.hlsl:285–307`](../Source/Runtime/Render/Shaders/Nature/River.hlsl#L285) · [`LegacyForwardFeatureAdapter.cpp:63–92`](../Source/Runtime/Render/Private/Features/LegacyForwardFeatureAdapter.cpp#L63) · [`DeferredRecipeFeatureAdapter.cpp:68–97`](../Source/Runtime/Render/Private/Features/DeferredRecipeFeatureAdapter.cpp#L68)

<a id="e17"></a>
### E17　火焰、烟雾与热扭曲

**P2 · 成本中 · 源码路径**　[交互细节](RenderingEffects.html#E17)

**当前实现**　已有 CPU billboard 实例、HDR flipbook 加色火焰、深度软交界烟雾、预乘或加权混合和反应遮罩。热扭曲使用位移场与 HDR 合成。不能由这条路径证明 GPU 模拟或网格粒子已经完整接入。

**优先实验**　先在粒子样例测排序、上传、屏幕覆盖和过绘。小范围热源可试限制扭曲合成区域，边缘须覆盖最大位移与滤波范围，域外维持原 HDR。当前独立合成目标先清屏，单缩 scissor 会留下清屏色，需连同预填或复制一起计时。

**代价与备选**　高覆盖烟雾可试半分辨率累积加深度引导重建。会增加深度读取与合成，前后景交界易出现轮廓。保留全分辨率回退。

**画质验收**　particle-fire 与 particle-smoke。对照柱前柱后、粒子穿插、近裁面、屏边、镜头切换和火焰拖尾。动态种子、发射顺序和 Tick 保持一致。

[`ParticleVfxSamples.cpp:559–575`](../Samples/RenderVerseSamples/Scenes/ParticleVfxSamples.cpp#L559) · [`ParticleBillboard.hlsl:200–212`](../Source/Runtime/Render/Shaders/Particle/ParticleBillboard.hlsl#L200) · [`ParticleBillboard.hlsl:310–350`](../Source/Runtime/Render/Shaders/Particle/ParticleBillboard.hlsl#L310) · [`ParticleFeaturePass.cpp:2552–2565`](../Source/Runtime/Render/Private/Passes/ParticleFeaturePass.cpp#L2552) · [`ParticleFeaturePass.cpp:4101–4118`](../Source/Runtime/Render/Private/Passes/ParticleFeaturePass.cpp#L4101)

<a id="e18"></a>
### E18　Bloom 与高亮保真

**P3 · 成本低 · 历史计时**　[交互细节](RenderingEffects.html#E18)

**当前实现**　曝光感知亮部提取、多级下采样与宽核合成在 HDR 阶段完成。展示场景按配置开启，当前实现已有金字塔复用。

**优先实验**　峡谷这条记录的 Bloom 组约 0.113 ms。优先保持亮部半径与能量，不把禁用 Bloom 当通用性能方案。分辨率和亮部覆盖升高时再测。

**代价与备选**　若带宽成为瓶颈，先核对最小两级是否能合并读写，严格保持同一曝光域。备选为分档减小核宽，需要重新验收高光形态。

**画质验收**　灯泡、窗外亮天、水面亮点和暗背景。固定曝光比较亮斑半径、峰值、能量衰减和运动闪烁。线性 HDR 与最终显示分别观察。

[`Bloom.cpp:152–181`](../Source/Runtime/Render/Private/PostProcess/Bloom.cpp#L152) · [`Bloom.hlsl:1–30`](../Source/Runtime/Render/Shaders/PostProcess/Bloom.hlsl#L1) · [`RainfallGorgeSample.cpp:254–263`](../Samples/RenderVerseSamples/Scenes/RainfallGorgeSample.cpp#L254)

<a id="e19"></a>
### E19　曝光、色调映射与调色

**P3 · 成本低 · 共享计时**　[交互细节](RenderingEffects.html#E19)

**当前实现**　展示场景常用手动 EV100。自动曝光另有 GPU 直方图和百分位适应。呈现要求色调映射和输出传递次序正确，调色位于显示链。暗角、色差、颗粒等底层效果的注册不保证每个场景启用。

**优先实验**　旧 Bistro Deferred 曝光、色调映射与调色合计约 0.231 ms。这组不能评估自动直方图的开销。只在启用自动曝光后，先量原子竞争与空区域分布。

**代价与备选**　若竞争明显，试工作组局部直方图后合并；若是 LDR 带宽瓶颈，再试融合兼容的逐像素效果。共享内存、指令数和管线排列可能增加。

**画质验收**　明暗穿越时观察 EV 曲线与适应速度，测试近黑阶、高光滚降、肤色与灰阶。按输出格式检查 sRGB 转换次数、抖动及色域，禁止双重色调映射。

[`Exposure.hlsl:82–106`](../Source/Runtime/Render/Shaders/PostProcess/Exposure.hlsl#L82) · [`PostProcessPipelineFeatureAdapter.cpp:427–448`](../Source/Runtime/Render/Private/Features/PostProcessPipelineFeatureAdapter.cpp#L427) · [`DefaultRenderComposition.cpp:164–188`](../Source/Runtime/Render/Private/Features/DefaultRenderComposition.cpp#L164) · [`RenderFrameTypes.h:553–577`](../Source/Runtime/RenderContracts/Include/RenderContracts/RenderFrameTypes.h#L553)

<a id="e20"></a>
### E20　Toon 与屏幕空间描边

**P3 · 成本中 · 源码路径**　[交互细节](RenderingEffects.html#E20)

**当前实现**　分段光照、阴影色、高光阈值与轮廓光有共享实现，描边依据材质身份、深度和法线检测。独立风格化样例比四个写实场景更适合判断质量。

**优先实验**　先针对斜边和远距离细线做连续覆盖试验；若 Toon 面积很小，统计可整块跳过的像素再考虑分块遮罩。

**代价与备选**　当前非 Toon 中心像素立即返回原色，可跳过无 Toon 中心像素的块。若预载邻域引导，才需要至多 6 像素采样边缘。引导图与分块本身也有成本。若稀疏帧收益无法抵消额外 Pass，保留全屏检测。

**画质验收**　stylized-materials 中固定相机再慢速旋转。检查内外轮廓、材质接缝、斜线台阶、细肢消失和非 Toon 表面串色，Forward 与 Deferred 各自复测。

[`ToonLighting.hlsli:8–35`](../Source/Runtime/Render/Shaders/Include/ToonLighting.hlsli#L8) · [`ScreenSpaceOutline.hlsl:100–127`](../Source/Runtime/Render/Shaders/PostProcess/ScreenSpaceOutline.hlsl#L100) · [`StylizedMaterialsSample.cpp:284–308`](../Samples/RenderVerseSamples/Scenes/StylizedMaterialsSample.cpp#L284)

<a id="e21"></a>
### E21　贴花、景深、运动模糊与大气 LUT

**P3 · 成本高 · 未接入**　[交互细节](RenderingEffects.html#E21)

**当前实现**　当前贴花通道报告 Unsupported，DOF 与 MotionBlur 也显式标记不支持。程序化天空或环境图并不意味着 GPU 大气散射 LUT 和空中透视已经接通。

**优先实验**　这些应进入能力建设清单。没有当前有效执行帧，就没有可收回的现有 Pass 成本。若场景需求明确，优先选择一个独立功能建立首次正确输出。

**代价与备选**　贴花可先做 Deferred GBuffer 后、光照前的盒体颜色投影。景深先验 CoC 与前后景分离，运动模糊依赖完整速度，大气 LUT 依赖天空和雾的一致能量。每条需独立预算。

**画质验收**　从请求、排图、实际执行、最终可见到关闭回退逐项取证。贴花看遮挡和重叠，景深看前景串色，模糊看静止与切镜，大气看地平线和昼夜变化。

[`DecalRenderer.cpp:337–352`](../Source/Runtime/Render/Private/Decal/DecalRenderer.cpp#L337) · [`DOF.cpp:27–37`](../Source/Runtime/Render/Private/PostProcess/DOF.cpp#L27) · [`MotionBlur.cpp:26–36`](../Source/Runtime/Render/Private/PostProcess/MotionBlur.cpp#L26) · [`AtmosphericScattering.cpp:14–26`](../Source/Runtime/Render/Private/Sky/AtmosphericScattering.cpp#L14)

## 6　下一轮验证与交付物

- **按同一版本采集。** 锁定程序与 shader 清单、Cooked 资源、设备驱动、分辨率、管线、机位、曝光、路线、模拟 Tick 和随机种子。先复测现状，单变量候选交替 AB/BA，保留每轮原始报告。不要和编译或其他 GPU 任务并行。
- **分三类结果。** 正常队列比较帧间隔、CPU 分段和 GPU 终端跨度。单队列比较同身份 Pass 的均值、P95 和覆盖率。画面另取同机位同 Tick 的静帧与连续窗口。对已宣称等价的改动逐像素核对，对随机算法按种子比较噪声与偏差，再测运动历史。报告 CPU、显存及额外步数，不能以更多等待换计时。
- **明确停点。** 基线与候选的工作量、身份或画面条件不可比时，先修实验。消失的 Pass 必须能证明输出确实无人消费或由等价路径接替。若新路径只改善单一小段而宽口径明显回退，保留原默认。若只为画质改进，应独立展示成本并明确哪些质量档愿意承担。
- **复算。** [离线评估页](RenderingEffects.html#proof) 内可下载 `verify_effects.py`，从仓库根运行 `py -3 -B -X utf8 <解压或下载目录>/verify_effects.py`，向标准输出写 JSON。需要现存 `build/win_x64_release/ShowcaseGpuPasses`、`ShowcasePerformance`、`RealScene/Previews`、`build/RenderQuality1212` 及仓库统计工具，不启动引擎。旧工件丢失时以本次报告为归档，不能当作新运行结果。
- **工件范围。** 成本地图 6 份、四项交替对照 32 份、light2 4 份，共 42 份。另有 M 版四组 16 份普通队列记录。引用与计算入口见 [GPU 汇总](../Samples/RenderVerseSamples/Tools/summarize_showcase_gpu.py)、[身份校验](../Samples/RenderVerseSamples/Tools/diagnose_showcase.py)、[成对对照](../Samples/RenderVerseSamples/Tools/compare_gpu_variants.py) 和 [仓库性能记录](../Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md#L102)。

### 效果分组清单

|互斥效果组|实际 Pass 名称，按帧汇总|
|---|---|
|SSR 与探针合成|`SSRHiZBase`、`SSRHiZReduce`、`SSRHiZTrace`、`SSRProbeIBLResolve`|
|GI 与镜面光追链|`DiffuseGICounterClear`、`DiffuseGIDiagnosticReadback`、`DiffuseGIReplacement`、`DiffuseGISpatial1`、`DiffuseGISpatial2`、`DiffuseGITemporalResolve`、`RayTracedDiffuseGI`、`RayTracingSceneBuild`|
|GTAO 五段|`GTAOBilateralHorizontal`、`GTAOBilateralVertical`、`GTAOHorizonSearch`、`GTAOSurfacePreparation`、`GTAOTemporalResolve`|
|不透明表面与深度|`DepthPrepass`、`ForwardSpecialOpaquePass`、`ForwardSurfaceDataPass`、`GBufferPass`|
|独立延迟光照|`DeferredLightingPass`|
|方向与局部阴影写入|`LocalShadowAtlasPage`、`ShadowPass`|
|相机与物体速度|`CameraVelocityPass`、`ObjectVelocityPass`|
|不透明与最终时域解析|`OpaqueSceneTemporalResolve`、`TAAResolve`|
|透明与透射深度|`TransmissionDepthPyramidMip0`、`TransmissionDepthPyramidMip1`、`TransmissionDepthPyramidMip2`、`TransmissionDepthPyramidMip3`、`TransmissionDepthPyramidMip4`、`TransmissionDepthPyramidMip5`、`TransmissionDepthPyramidMip6`、`TransparentMeshReactiveClear`、`TransparentSortedAndAdditive`、`TransparentTemporalCandidates`、`TransparentTemporalResolve`、`TransparentWeightedBlendedOIT`、`WeightedBlendedOITClear`、`WeightedBlendedOITComposite`|
|共享颜色与深度快照|`OpaqueSceneColorPyramidBase`、`OpaqueSceneColorPyramidMip1`、`OpaqueSceneColorPyramidMip2`、`OpaqueSceneColorPyramidMip3`、`OpaqueSceneColorPyramidMip4`、`OpaqueSceneColorPyramidMip5`、`OpaqueSceneColorPyramidMip6`、`SceneDepthSnapshotCopy`|
|体积光与雾|`FroxelVolumetricInjection`、`FroxelVolumetricOpaqueComposite`、`FroxelVolumetricTemporalResolve`、`FroxelVolumetricZIntegration`|
|河面|`RiverSurface`|
|Bloom|`BloomCompositePyramid`、`BloomDownsample1`、`BloomDownsample2`、`BloomExtract`|
|曝光、映射与调色|`ColorGrading`、`ExposureAdaptation`、`ToneMapping`|
|天空与初始化|`ReactiveMaskInitializePass`、`SceneColorInitializePass`、`SkyboxPass`|
