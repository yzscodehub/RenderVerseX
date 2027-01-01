# 真实场景渲染性能与技术选型

本页细化 [实施计划](UPGRADE_PLAN.zh-CN.md) 的 M2、M3 和 M7。目标仍为 RTX 4070 Ti、Release、原生 2560 × 1440。主路径先在 DX12 验证。表中把已采集的成本、技术选择和启用条件分开，保留未达标和失败记录。

## 场景命中照明与成本

`--scene-gi diffuse` 追踪接收面入射光，保留该场景原有的屏幕反射设置。`--scene-gi lit` 还用材质命中着色处理镜面，并关闭独立 SSR。两种模式都显式要求 High、Deferred、DX12 或 Vulkan 和明确提交路径。`--scene-gi-samples` 接受 1 至 8 的单个整数，默认 1。实时与电影配置分别记录。引擎仍按着色器支持、资源就绪情况、实际分辨率与计数器容量检查请求，未传这些参数时继续沿用场景配置。

先用本文的 Release 构建命令生成 Release 宿主与着色器，按[样例说明](README.md)准备四景 Cooked 资产。以下示例在仓库根目录的 PowerShell 7 运行，Python 环境需要能运行工程的测量脚本。每组使用新标识，已有证据不会被替换。

```powershell
$study = @{
    BuildDir = 'build/win_x64_release'
    Preset = 'win_x64_release'
    Backend = 'dx12'
    Scenes = @('bistro-showcase','authored-living-room','roadside-station','rainfall-gorge')
    ShowcaseProfile = 'realtime'
    RenderPath = 'direct'
    SceneGI = 'diffuse'
    SceneGISamples = '1'
    BorderlessWindow = $true
}
$run = 'incident-' + [guid]::NewGuid().ToString('N')
& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 @study -RunId "$run-image" -Configuration Release -Pipelines deferred -View hero -Width 2560 -Height 1440 -CaptureTick 120
& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 @study -RunId "$run-static" -Pipeline deferred -View hero
```

运动组另用一个标识并传 `-Motion`。客厅、Northline、Bistro 使用各自的巡游，峡谷使用 walkthrough。切换到 Vulkan 时，保持同一画质、分辨率和场景选择，单独运行。图像用 `RealScene/Captures/<RunId>/study.json` 复核，成本用 `ShowcasePerformance/<RunId>/summary.json` 和每轮的 `frames.json` 复算。

- 每轮从预热后的第 61 个逻辑帧起，使用 300 个连续的 Present 返回间隔。平均 FPS 用间隔数除以总秒数。P95 和 P99 取第 285、297 个排序项。长帧按原始间隔严格大于 16,670,000 ns 统计。
- 常规计时无截图和逐 Pass 图形队列探针。SceneGI 每帧另有 128 B 诊断复制，最后一次被测呈现会显式等待结果。报告中的 `renderDiagnostics.sceneGIExecutionReceipt`、射线、命中、灯光和历史计数对应最后一帧。逐帧序列单独记录 CPU、GPU、呈现、内存采样、提交和工作量。
- Windows DX12 每轮需同时达到平均 60 FPS 和 P95 不高于 16.67 ms。新 SceneGI 实时报告在 `sceneGIBudgetPolicy` 中声明硬门槛和参考后端，Vulkan 的同口径未达标轮次保存在 `referenceMisses`。原生错误、缺帧、错误模式或缺少回执在两端都使测量失败。没有这项声明的旧报告仍保留生成时的退出状态。电影档单列成本。
- [第四批记录](../../ArchitectureReview/RenderingTransport.md)给出全密度参考的范围和已知偏差。四景实时资格还要求可扩展 GI，峡谷和 Bistro 还需同时证明虚拟几何实际执行。

### 第五批的逐项对照

使用 [六组光学检查](../../ArchitectureReview/SceneSampling.md) 比较遮罩精简与共享采样。只有显式选择实时档、`-SceneGI diffuse` 和每像素一个样本时，才可使用 `-SceneGIMask alpha` 或 `-SceneGIProbes`。单独传 `-SceneGIMaskAudit` 可统计完整路径的遮罩候选，`-SceneGIMask compare` 已经统计并比较两次计算。这两种审计仅用于图像检查。

`-SceneGIComparisonRound` 为一个已通过光学检查的变体启动一个独立进程，供外层脚本安排正反序。要求单一场景和后端、Direct 运动测量、无额外插桩。阶段试验用 `-Motion -MotionEndTick 900` 匹配巡游镜头，预热 60 帧再看 840 个间隔。报告标记 `performanceQualification=false`，仍记录单轮是否超时。默认资格命令保留 4 轮，不能拿这类单次进程替代最终要求。

## 渲染预算对照

给一次独立的 `CaptureRealScenes.ps1` 采集加 `-RenderBudgetMiB 4096`，或给样例程序加一次 `--render-budget-mib 4096`。数字须为正整数，单位 MiB。未传参数时保留原分配方式。请分别使用未占用的 RunId，固定相同可执行文件、Cooked 目录、后端、档位和机位。

读取、解码、排队、暂存与设备各自采用这个上限。设备用量合并暂存、驻留和退役，取 `renderDiagnostics.workBudget.peakDevice` 的峰值。GPUScene 表和暂存已包含在几何用量中，见 `gpuSceneBudget`，不要再次相加。预算模式的图内资源池按需分配，临时槽无法取得额度时不会改走直接分配。检查关停报告 `shutdownWorkBudget` 的设备余额和拒绝记录。硬拒绝、未呈现或缺少证据均不能作为正常画面。

[第三批测量与范围](../../ArchitectureReview/RenderingResidency.md)说明了哪些支出已计入。额度不涵盖所有光追加速结构、非池化历史、驱动私有空间或文件系统缓存。预算开关和诊断窗口均不参与原生帧率基线。

## 诊断目录与单灯漫反射对照

在已配置的 Release 树中，先显式构建场景宿主和需要的着色器目标。默认捕获、普通计时和提交对照会校验源输入、烘焙器和产物内容。缺失或不一致时，重新构建对应目标。启动脚本不负责重烘。重新发布会保留上一套目录，便于核对与恢复，磁盘占用会增加。

```powershell
cmake --build build/win_x64_release --config Release --parallel 6 --target RenderVerseSamplesCooked RVXGfx25CandidateCookedShadersDX12 RVXGfx25CandidateCookedShadersVulkan
```

在仓库根目录用 PowerShell 7 采一对固定机位。每次运行需选择未使用的编号，保留整套 `RealScene/ShaderVariants` 和 `RealScene/Captures` 记录。

```powershell
$tools = './Samples/RenderVerseSamples/Tools'
$study = 'room-reference-01'
& "$tools/CookDiagnosticShaders.ps1" -RunId $study -Variant RoomPointBounce
$settings = @{
    BuildDir = 'build/win_x64_release'
    Preset = 'win_x64_release'
    Configuration = 'Release'
    CookedShaderRoot = "build/win_x64_release/RealScene/ShaderVariants/$study/Shaders"
    Backend = 'dx12'
    RenderPath = 'direct'
    ShowcaseProfile = 'cinematic'
    Scenes = 'authored-living-room'
    Pipelines = 'deferred'
    View = 'hero'
    Width = 2560
    Height = 1440
    CaptureTick = 120
    Probe = 'exposure'
    RoomGI = $true
    RoomGIView = 'raw'
    RoomGISeed = 2603
    RoomExposureEV100 = 1
}
foreach ($mode in 'off','20') {
    & "$tools/CaptureRealScenes.ps1" @settings -RunId "$study-$mode" -RoomGIPoint $mode
}
```

默认客厅不创建实验灯。`off` 保留一盏 0 cd 灯和遮挡查询，用于同种子相减。`20` 和 `40` 以坎德拉为单位，`moved` 在另一固定位置使用 20 cd。检查 `renderDiagnostics.pointBounce` 的帧号与呈现、历史和曝光一致。天花板接收区不应有灯光直射，比较同种子 `meanTotalRadiance` 的开关差值与 `meanIndirectRadiance`。这些量为显示映射前的线性辐亮度。单对截图只检查数据链路，不能判定光能误差、运动稳定性或实时帧率。

若要单独评估小光源，使用另一个编号将烘焙参数改为 `-Variant RoomPointCone`，并在两次采集命令上都加 `-RoomGIPointCone`。使用新目录，每次更新着色器后重新烘焙。原方法复用主光路的余弦采样，锥采样只对点灯增量增加朝向灯球的首击。环境与自发光沿用原路径。灯球过近时复用已有首击，完全在接收面背后或采样方向落到下半球时贡献为零，不重抽。两种方法都只计算不透光首击上的一次漫反射，不能从中推断多次反弹或透射焦散。

`pointBounce.sampling` 应对应 `cosine` 或 `cone`。接收区的 `coneRays + reusedRays + zeroSamples` 应等于 `primaryRays`，全屏对应字段带 `global` 前缀。此固定机位的接收区应完整看到灯球所在方向，锥采样组要求 `coneRays == primaryRays`。核算工作量时，将额外的 `globalConeRays` 和 `globalVisibilityRays` 与原有 `diffuseGIRays` 分列。重复采集时固定功率和种子组合，按逻辑 Tick 和抖动配对，每次以自己的呈现序号核对曝光与历史。

单独研究 SSR 时，改用新编号运行 `CookDiagnosticShaders.ps1 -Variant SSRFootprint`。仅在 `MeasureShowcasePerformance.ps1 -TraceGpuPasses` 下使用 `-DiagnosticShaderRoot` 和可选的 `-GpuReadyMaxFrames`（512 至 10000）。同时保留默认着色器的同条件对照。图形队列上的独立计时只能支持该测量模式下的结论。

## 2026-12-19　集成更新

[优化实施与分组验收](../../ArchitectureReview/OptimizationProgress.md) · [本机逐帧实测](../../build/RenderQuality1219/OptimizationEvidence.html)

本轮在 GPUScene 扩容前后分别验证。最终 Release 宿主 `AB825639D51E` 的 Bistro 2K DX12 提前准备全程两组共 8/8 轮达标，串行对照 2/4。保留各自的超预算帧、GPUScene 容量变化与此前未达标组。Direct、Auto 提交规则及原有画质设置不变。后文是此前的阶段数据。

电影档客厅可在 DX12 或 Vulkan 用 `-RoomGI -RoomGIView history -CaptureWindow 8` 采集历史窗口。限定静态 Hero、2560 × 1440、Deferred High Direct。Vulkan 必须有独立原生验证，且每帧都由 #13 提交 GI 历史。完整命令与逐帧回执条件见[实施记录](../../ArchitectureReview/RenderingHistory.md)。窗口输出经过显示映射的漫反射历史诊断，不作 beauty 或 FPS 验收。

## 测量规则

配对时保持引擎实际加载的资产根目录及目录清单路径不变。即使包内容相同，改变加载位置也可能影响材质与网格的排序，进而改变局部像素或光线统计。比较工具读取原机报告记录的绝对路径，保留大小写，允许跨平台读取归档。只移动报告的存放位置不影响比较。替换诊断着色器仍遵循各自的实验约束。

| 问题 | 使用的证据 | 不能从中推断的结论 |
| --- | --- | --- |
| 玩家等了多久 | 常规队列策略下每次 Present 返回的连续间隔。统计整轮平均 FPS、P50 和 P95 | 有限帧宿主每次等待同一序号的呈现。结果不能外推到允许跳帧的交互模式 |
| CPU 在做什么 | 独立的 `-TraceSetup` 进程。主线程更新和等待、渲染线程准备、图构建、录制、提交及绑定创建量 | 子范围包含在父范围中，不能把所有事件相加。等待时间可能与渲染执行重叠 |
| GPU 在做什么 | `-TraceGpuPasses` 从启动到退出使用 GraphicsOnly。时间戳经同一 Graphics 完成令牌回读。分别记录终端区间、图包络和每个执行序号 | 诊断会改变队列调度，不能以诊断区间替代正常多队列关键路径或 FPS |
| 合批是否真的减少了绘制 | 另起 `-RenderPath gpu-driven -Probe gpu-culling` 抓帧，确认帧号、录制代次和完成值，分别检查源包、可见实例、提交组和有效间接命令 | 未读回的 CountBuffer 只知道上界。合批减少、视锥外物体减少和遮挡剔除是三项不同的工作 |
| 画面是否变化 | 同一场景包、视角、Tick、种子、曝光、档位、分辨率和管线的原生像素比较。静帧加运动窗口 | 同管线 Direct 与 GPU Driven 可以精确比对。两种光照管线仍需分别检查材质、阴影、透明及局部误差 |

三个测量入口复用同一份 Cooked 宿主、实景清单和 Shader 清单。每次运行单独占用新目录。GPU 逐 Pass 诊断复用已有原生查询槽，预热 60 帧后采 300 帧。它检查发布、提交、呈现和源帧收据，缺帧、回退、时钟不一致及失效的图记录均应失败。重复的 Pass 名按执行序号保留，聚合时先按帧合计，再算分位数。

```powershell
$tools = 'Samples/RenderVerseSamples/Tools'
$sample = @{ Backend = 'dx12'; Scenes = 'bistro-showcase'; ShowcaseProfile = 'realtime'; Pipeline = 'deferred'; RenderPath = 'direct' }
& "$tools/MeasureShowcasePerformance.ps1" @sample -RunId bistro-setup-a -TraceSetup
& "$tools/MeasureShowcasePerformance.ps1" @sample -RunId bistro-gpu-a -TraceGpuPasses -PythonExe python
python -B "$tools/summarize_render_setup.py" build/win_x64_release/ShowcasePerformance/bistro-setup-a
python -B "$tools/diagnose_showcase.py" --cpu build/win_x64_release/ShowcasePerformance/bistro-setup-a --gpu build/win_x64_release/ShowcaseGpuPasses/bistro-gpu-a --output build/bistro-analysis-a.json
& "$tools/CompareDrawSubmission.ps1" -Backend dx12 -Scenes bistro-showcase -Pipeline deferred -RunId bistro-pairs-a -Pairs 4 -Frames 300
```

使用 PowerShell 7 和可执行的 Python 3 路径。普通测量去掉两种 Trace 开关。路径对比先验证同一管线下画面完全相同，再轮换 Direct 和 GPU Driven 的进程顺序。压测时关闭 VSync，保留加载和预热时间。普通测量每轮都要达到 60 FPS 且 P95 ≤ 16.67 ms，未达目标的报告也要保留。

## 渲染线程调度实验

在 Windows DX12 下给 `-TraceSetup` 增加 `-TraceWorker default` 或 `-TraceWorker normal`，只切换专用渲染线程的优先级。保持进程、亲和性、画质和提交路径一致。对每个场景交替运行 AB、BA、AB、BA，再用 `compare_render_workers.py` 的四组 `--pair 默认目录 正常目录` 和 `--output 结果.json` 检查进程窗口、设备、工作量和原始帧记录。处理器位置是离散采样，线程周期计数不用于换算毫秒。

- `worker-gorge1` 四对各 300 帧。平均呈现间隔从 16.12 ms 降至 14.16 ms，图构建从 6.05 ms 降至 5.38 ms，录制从 3.16 ms 降至 2.49 ms。正常优先级的四轮 P95 分别为 15.26、16.17、17.14、15.92 ms。GPU 终端跨度从 6.92 ms 变为 6.97 ms。这组实验能说明 CPU 调度值得关注，仍不能通过正式帧率验收。
- `worker-bistro1` 第四轮默认组的 GPU 场景分配量为 5,373,952 字节，其余为 2,686,976 字节。该轮末帧保留了两套缓冲区，比较器拒绝了整组。保留原始记录。后续版本在 GPUScene 新建缓冲区组时记录镜像版本、容量不足、不可用和等待完成的组数。旧日志无法追溯当时的具体原因。
- `worker-bs11` 使用同一 Release 程序 `6F1386C6DC50`。八次启动的分配量均为 2,686,976 字节，通过身份、工作量和进程顺序检查。正常优先级的四组平均呈现间隔为 31.14 ms，对照为 39.26 ms。每组的平均间隔和 P95 都下降。CPU 渲染线程均值由 34.64 变为 26.96 ms，GPU 终端跨度均值由 7.95 变为 7.84 ms。采样来自本机，其他处理器和系统调度策略需单独验证。

Windows 实时展示档显式请求 DX12 时，专用渲染线程请求正常优先级。系统拒绝时记录警告并继续。Bistro 交互宿主的 Auto 解析为 DX12 时也使用正常优先级。其他档位、后端和普通宿主沿用原策略。显式 `-TraceWorker default` 仍测量初始线程策略，`normal` 必须实际设置成功。未改变进程优先级、亲和性或 Auto 提交策略。

## Bistro 的 CPU 优化与画面检查

对照使用 RTX 4070 Ti、驱动 32.0.16.2140、DX12、Release、2560 × 1440、Realtime、Deferred、Direct、Hero。正式计时不启用 Trace。每个版本连续启动四次，每次预热 60 帧再测 300 帧。平均 FPS 由 1,200 个呈现间隔的总时长计算，P95 从同一批原始间隔排序取得。各版本依次测量，不能将全部变化归因于单个改动。上面的线程实验独立交替运行。

- 静态镜头第二次使用相同绘制计划时，保存一份经过验证的独立副本。之后按值核对四个 Pass、所有条目和深度位模式。顶层帧身份每帧核验。缺少副本或数据变化时执行原有完整检查。
- Deferred 只复用材质分类的 CPU 数据。每次录制仍创建并提交独立缓冲区。命中时复查材质和纹理可用性，覆盖已申请清退但注册表版本尚未变化的窗口。视图提交后重新标记本次使用。重复材质回执先校验，只有插入或更新时才复制纹理列表。
- 深度和阴影按页准备刚体常量，各自保留正确的历史投影矩阵。Direct 路径只复制选中的子网格范围。保留实例化、蒙皮和旧版全量查询的处理规则。

| Release 实测 | 基线 AFD45F319710 | 第一批 6F1386C6DC50 | 集成版 471594550E4F |
| --- | ---: | ---: | ---: |
| 平均 FPS | 19.28 | 22.33 | 31.70 |
| 平均呈现间隔（ms） | 51.87 | 44.78 | 31.54 |
| 呈现间隔 P95（ms） | 66.54 | 53.81 | 42.43 |
| 渲染线程处理（ms） | 46.20 | 38.99 | 27.25 |
| 帧策略（ms） | 3.67 | 2.33 | 1.86 |
| 渲染图构建（ms） | 16.89 | 13.45 | 9.93 |
| 命令录制（ms） | 15.22 | 13.87 | 8.63 |
| GPU 终端跨度（ms） | 8.39 | 7.97 | 7.63 |

集成版四轮各为 32.08、30.79、33.25、30.82 FPS，均未达到 60 FPS。帧策略、构建和录制均包含在渲染线程处理内。三版每帧均有 2,113 次不透明绘制、1,257 次方向光阴影绘制、475 次局部阴影绘制和 2,686,976 字节 GPU Scene 分配。未减少采样或调整光照。第一批包含静态计划、分类表、视图复用和刚体批量上传。集成版再加入子网格查询、延迟复制材质回执与正常线程优先级。

两批均与基线比对原生 2K 的 Street 静止九帧、Hero 漫游九帧以及 Deferred 和 Forward+ 各一张 Hero 图。全部 20 帧逐像素相同。另核对了各帧的可见性、透明排序和阴影计数，以及终帧的材质描述内容。注册表版本号随异步加载先后变化，只在本进程内验证。集成版的两条管线还分别通过 GPU Driven 的裁剪与间接参数读回，各自与 Direct 终帧相同。此项不改变 Auto。

原始数据位于 `build/win_x64_release/ShowcasePerformance` 下的 `bs11-a-bench`、`bs11-b-bench` 和 `bs11-c-bench-retry`。跨版本核验见 `build/RenderQuality1212/bs12-comparison-retry.json`。首次集成版诊断出现零尺寸帧缓冲，首次正式测量出现已提交未呈现帧。两次无效运行均保留，分别从头重跑，未拼接数据。

最慢 5% 的 60 帧里，呈现间隔平均 48.15 ms，渲染线程处理平均 42.25 ms，其中图构建 15.46 ms、命令录制 13.02 ms。GPU 终端跨度仍为 7.63 ms。这 60 帧的均值和上表的 P95 是两个不同的统计量。

### 静态复用、资源状态和移动镜头

上一轮集成版 `471594550E4F` 的图构建和命令录制合计占用 18.56 ms。根据 `bs11-c-trace-retry` 的结果，这一轮在保留相机、曝光、着色器和绘制内容的条件下处理了以下开销。

- ECS 只在对象集合、资产解析和发布结果完全匹配时复用已接受的数据。反射探针参与成员身份和清退判定。相机移动时重新计算可见性、深度与透明排序，保留可复用的材质分类和阴影数据。
- Direct 复用已验证的静态绘制计划、实例分组、阴影投射物检查和刚体常量页。图录制持有独立的资源引用。设备异常、提交中断、资源失效或内容变化会阻止相应复用。资源释放仍需要 GPU 完成及现有呈现确认。
- 资源可用性查询一次读取同一原子字内的代际和状态。需要内容版本和替换结果时仍使用完整查询。该判断不保证未来继续可用，不能代替提交资源保活。新增的网关虚方法提供默认实现，预编译使用方需重新构建。
- 只有投影完全相同时才复用分簇光照的网格包围盒。各光源按当前相机重新变换。保持 Direct 默认路径，未改 Auto、Golden 或画质设置。处理器集合和高 QoS 的试验未获得稳定收益，均已撤除。

版本 `ED40EA738A69` 的四轮 Street 平均 69.37 FPS，最慢一轮的呈现间隔 P95 为 16.15 ms。Hero 平均 60.46 FPS，最慢一轮 P95 为 18.76 ms，未达标。带埋点的单轮漫游中，视图重建约 5.52 ms。诊断帧率不能用于四轮验收。原始结果见 `build/RenderQuality1212/street60-8-comparison.json`。

复测时给每个机位指定新的 RunId，保持默认 60 帧预热和 300 帧采集。加上 `-TraceSetup` 可以独立采集一次 CPU 分段计时，加上 `-Motion` 可测试漫游。

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId bistro-street-repeat-01 -Scenes bistro-showcase -Backend dx12 -RenderPath direct -Pipeline deferred -View street
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId bistro-hero-repeat-01 -Scenes bistro-showcase -Backend dx12 -RenderPath direct -Pipeline deferred -View hero
```

### 历史集成版 E9C1F54838BA

本组沿用 RTX 4070 Ti、DX12、Release、原生 2560 × 1440、Realtime、Deferred High、Direct 和关闭 VSync 的设置。每行四轮，共 1,200 个连续呈现间隔，每轮舍弃 60 帧预热。稳定 60 FPS 要求每一轮平均帧率至少 60 且呈现间隔 P95 不超过 16.67 ms。漫游只覆盖确定性路线的第 61 至 360 Tick。GPU 终端跨度与 CPU 耗时有重叠。

| 场景 | 四轮 FPS | 综合 FPS | 综合 P95（ms） | 最慢一轮 P95（ms） | 渲染线程（ms） | GPU 终端跨度（ms） | 四轮验收 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |
| Street 固定机位 | 70.09、70.41、71.18、70.07 | 70.43 | 15.21 | 15.38 | 11.15 | 8.15 | 通过 |
| Hero 默认机位 | 62.01、62.81、62.21、63.16 | 62.54 | 17.24 | 17.47 | 12.90 | 7.98 | 未通过 |
| Hero 漫游 | 36.89、37.09、37.46、37.52 | 37.24 | 28.43 | 28.92 | 21.46 | 8.22 | 未通过 |

与 `471594550E4F` 的同机位对照中，Hero 平均帧率从 31.70 提高到 62.54 FPS，渲染线程均值从 27.25 降至 12.90 ms。图构建从 9.93 降至 4.49 ms，录制从 8.63 降至 4.37 ms。1,200 帧中 Hero 有 134 帧超过 16.67 ms，Street 有 9 帧。Hero 四轮 P95 依次为 17.47、17.12、17.39、16.62 ms，只有最后一轮达到要求。最慢的 60 帧中，图构建和录制平均分别为 5.13、4.81 ms。

- 相机单独运动时，根相机的朝向直接根据当帧位置计算。变换层级按写入版本检查独立根节点，前帧和渲染变换分别记录各自的同步位置。空间索引核对所有写入后只更新命中的单项。网格投影逐对象核对当前和历史变换。每个阶段在结构或依赖变化时保留原有完整处理，确认变化集仍需线性扫描。
- 注册表为常用槽位建立有容量上限的指针索引，查找仍检查代际和可用性。RenderGraph 在首次需要分层状态时分配访问表，保留无消费者导入的初始状态，并处理仅导出的分层过渡。
- 在 `street60-9-motion` 与 `street60-10-motion` 的单轮 CPU 诊断里，Engine Tick 从 10.13 降至 4.81 ms，渲染线程仍为 21.89 ms，其中视图重建约 5.25 ms。两次诊断及四次正式漫游均按 Tick 对比可见对象、不透明绘制、阴影、包引用和上传量。后续移动镜头和固定机位的结果见下方漫游专项。
- 保留波动记录。中间版 `C2294846C37C` 的 Street 四轮只有 39.06 FPS，同一程序后续单轮诊断为 67.58 FPS。两次运行测量条件不同，现有数据不能确定波动原因。各版顺序运行，不将差值归因于单项改动。
- 此阶段对比起点的 20 帧全部逐像素一致，包含静止、漫游和两条光栅管线。固定机位和原始帧哈希见 `build/RenderQuality1212/street60-10-comparison.json`。各轮原始结果见 `build/win_x64_release/ShowcasePerformance/street60-10-{road-bench,bench,tour-bench}/summary.json`。样本一致性不能代替整段漫游的视觉验收。

## Bistro 漫游 CPU 专项

Windows DX12、RTX 4070 Ti、Release 宿主 `4F8CC475C148`、原生 2560 × 1440、Realtime、Deferred High、Direct。每组四次独立启动，关闭 VSync，预热 60 帧。检查每一轮的平均 FPS ≥ 60、连续 Present 返回间隔 P95 ≤ 16.67 ms。综合 FPS 按所有帧的总时间计算，P95 采用排序后的最近秩，按未取整的值判定。GPU 列为各帧终端时间跨度的均值，多队列重叠时不能与 CPU 相加。

Bistro 的 DX12 实时档 Direct 自动漫游在不限帧数时默认启用提前准备。有限帧基准使用显式参数，保留串行控制组。普通交互模式允许用户自由移动，按实际窗口单独验证。

| 机位与测量 Tick | 综合 FPS | 综合 P95（ms） | 最慢一轮 P95（ms） | 渲染线程（ms） | GPU（ms） | 超预算帧 | 达标轮数 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Hero 漫游，61–360 | 74.65 | 14.57 | 14.80 | 12.88 | 7.54 | 4/1200 | 4/4 |
| 同路线复测 | 76.44 | 14.49 | 15.36 | 12.57 | 7.08 | 6/1200 | 4/4 |
| Hero 漫游，61–620 | 73.46 | 15.49 | 15.84 | 13.07 | 7.13 | 23/2240 | 4/4 |
| 串行对照，61–360 | 63.85 | 16.89 | 17.51 | 12.48 | 7.07 | 76/1200 | 2/4 |
| 串行对照，61–620 | 58.70 | 20.47 | 21.97 | 13.20 | 7.08 | 849/2240 | 0/4 |
| Hero 固定 | 70.68 | 15.37 | 15.71 | 11.19 | 7.45 | 6/1200 | 4/4 |
| Street 固定 | 79.99 | 14.18 | 14.95 | 9.57 | 7.35 | 9/1200 | 4/4 |

两组 300 帧和一组 560 帧的提前准备测试共 12 轮，全部通过。综合 74.52 FPS，合并 P95 为 15.10 ms，P99 为 16.43 ms。4,640 帧中有 33 帧超过 16.67 ms，最长 25.03 ms。延长路线的四轮 P95 为 15.84、15.50、15.20、14.56 ms。它测至最后一个镜头关键帧，不计入相机在终点停留的时间。串行对照与提前准备按组先后运行，负载和线程调度会影响差值。初版 `tourcpu-ref-tour-bench` 受并行编译影响，仅作记录。

### 移动镜头的 CPU 成本

相同 300 个相机 Tick，对照 `street60-10-tour-bench` 与 `tourcpu-m-tour-bench`。各阶段含有嵌套，不能将可见性和场景应用相加。

| 每帧均值（ms） | 场景应用 | 其中可见性和绘制准备 | 策略 | 建图 | 录制 | 渲染线程 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 原版 E9C1F54838BA | 5.46 | 5.22 | 1.75 | 4.81 | 6.75 | 21.46 |
| 当前 4F8CC475C148 | 1.59 | 1.37 | 0.75 | 3.77 | 4.31 | 12.88 |

- ECS 用写入版本、写入对象和结构身份识别只变更相机的帧。版本断开或证据不足时完整重建。相机移动仍重做视锥测试、深度、透明排序和当前可见成员投影，灯光视野独立判断阴影投射物。
- 复用相机无关的分类和分组，重算当前绘制计划并检查来源、实体代际及上一帧变换。冻结数据的深度和阴影复制与排序共用任务。Direct 不透明和阴影包在图装配期间并行校验。图的最后一个引用释放后，每个渲染器最多留一套空向量，合计上限 18 MiB，不缓存旧帧内容和资源引用。
- 刚体常量按 256 字节槽写入，页内尾部补零。灯光索引流按 4 KiB 容量复用已退休缓冲区，独立 300 帧诊断中创建次数从 205 降到 0。DX12 从管线布局读取预计算的描述符表、CBV 和动态偏移索引，稀疏高编号仍查表。每次写入实际地址，继续校验布局和偏移数量。
- 最多提前准备一帧。上一帧精确呈现后才移交新帧。拒绝发布不推进呈现历史，抓帧窗口逐帧串行确认。交互自动漫游遇到窗口失效时重新等待可用表面。主线程 `hostNs.engineTick` 扣除了门控等待，`frameWait` 归属于被等待的呈现帧，相邻帧的 `toMeasurement` 可以重叠。
- 在同一个进程中，曾测得全部采样点在高性能核心的帧平均渲染用时 13.74 ms，全部在低性能核心时为 24.70 ms。随后 `tourcpu-k-worker-study` 交替进行四对相同工作量的测试，正常调度平均间隔 13.52 ms，立即设置性能核偏好为 13.64 ms，四对都稍慢。本版相同程序的四组配对诊断中，正常调度和立即设置偏好的平均间隔分别为 13.38 和 13.42 ms。只按阶段采样，不能推算整帧驻留时长。
- Windows 实时档 Bistro 在 DX12 下保留系统默认核心选择，包括 Auto 解析至 DX12 的交互宿主。仅在连续三次呈现的 CPU 工作均超过 16.67 ms 且每次渲染开始和结束都采到较低性能核心时，专用渲染线程才尝试一次 [Windows CPU Sets](https://learn.microsoft.com/en-us/windows/win32/procthread/cpu-sets) 软偏好。排除图像获取、提交和 Present 等待。已有 CPU 集或亲和性限制、处理器组不受支持、可用高性能物理核心不足两个时沿用系统调度。没有更改进程优先级、电源方案或 Auto 绘制策略。
- 固定 Hero 在上版 `BDC614EBF307` 的一轮 P95 为 16.6816 ms，按原标准未通过。静止视图和仅相机变化的视图现在都能并行准备大批量显式 Direct 绘制。原有静止覆盖和时域历史判定保持不变。两次 300 帧诊断中，静止图构建从 4.476 降至 3.911 ms。新版 300 帧均取回空闲向量并启动并行绘制包校验。
- 回放旧版四份线程轨迹，按当前 CPU 预算规则模拟，其中三份首次达到触发条件的 Tick 为 63、106、63，另一份从未触发。当前程序记录了两次实际申请，均成功。一次发生在延长路线串行对照预热期间，另一次在提前准备版第 1 轮的呈现序号 1877。后者对应第 62 帧，第 61、62 帧分别为 22.20 和 22.91 ms，随后 60 帧平均 14.46 ms，均在预算内。此为时序观察，不能确定单项因果。上版的一次线程诊断中，窗口在采集前被最小化，恢复后采到连续 300 帧，仅作诊断。

### 画面与交互证据

- 第 16–24、112–120 帧的运动窗口、9 帧静止窗口与 Hero 两条光栅路径单帧，共 29 帧分别匹配旧版图像。其中 20 帧对照 `E9C1F54838BA`，第 112–120 帧对照 `651CAA3DDE18`。第 412–420、612–620 帧另有 18 帧匹配本版串行对照。检查原生像素、机位、材质内容、绘制统计和调试队列。后段画面还与 `C61EBECEE835` 的原生读回一致。计时测试逐帧核对工作量。对照覆盖抽样窗口，不能证明整段路线没有闪烁。
- Hero 的 Deferred 和 Forward+ 分别完成 GPU Driven 原生回读。两条管线的 2,113 个不透明可见包对应 413 次间接提交，Forward+ 另有 2,031 个深度可见包和 379 次间接提交。与各自的 Direct 图像完全一致。检查完成令牌、可见性覆盖及间接参数，不据此推断速度或更改 Auto。
- 客厅、Northline、Rainfall Gorge 的 2K 实时档 Hero 读回与 `packed-view-3/4/7` 各自像素和工作量一致。旧程序的着色器清单与本版有差异。三景分别核对了 19、53、17 份材质内容，忽略进程内槽位编号。该项只验证单机位图像。
- 更新清单时保留原版，核对目录和 852 个已烘焙文件。Bistro 条目保留 24 和 120，增加 420 和 620。相对先前 Release 包，完整源清单还包含仓库已有的 Rainfall Gorge 登记。未调整相机、着色器、曝光、灯光、采样、阴影或 Golden。
- 独立实时窗口启用 VSync 并记录输入。25 次 A/D 交替按键方向全部正确，400 帧相机位置与呈现序号匹配，70.43 FPS，P95 15.82 ms。Auto 后端启动实际选择 DX12，最小化再恢复到 2K 后，记录了 423 次相机位置变化且帧号递增。从创建进程到第一次观察就绪帧用时 14.91 秒，包含加载和预热。交互探针只做诊断，不计入上述 12 轮。
- 扩大移动范围后，9 段 WASD 输入均沿预期方向移动，水平累计 28.41 米，距起点最远 4.42 米。660 帧平均 69.40 FPS，P95 16.66 ms，有 33 帧超过 16.67 ms。所有呈现序号连续。早期 `tourcpu-l-traverse` 有一段向前输入提前停止，原报告保留。
- 历史报告保存在 `build/win_x64_release/ShowcasePerformance`。早期 `tourcpu-i-tour-bench` 首次达标后复测失败，`tourcpu-j-tour-bench` 综合 P95 为 18.16 ms。随后 `C61EBECEE835` 通过两组标准测试和延长路线，仍出现个别超过 40 ms 的尖峰。另一次带采样诊断发现等待可见性排序与复制耗时 8.68 ms。不同进程的慢帧不能逐个对应，尚不能把每个尖峰归因于该任务。

### 复测

构建 Release 并准备好 BistroCooked 和 DX12 着色器后，每次测量使用新的 RunId。移除 `-PrepareAhead` 得到串行对照。诊断时使用标准长度并加 `-TraceSetup`，也可以加 `-TraceWorker normal` 或 `-TraceWorker performance`。按 AB、BA、AB、BA 运行后，用 `compare_render_workers.py --motion` 传入四组 `--pair 正常目录 即时偏好目录`。

```powershell
$measure = "Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1"
$motion = @{ Scenes='bistro-showcase'; Backend='dx12'; Pipeline='deferred'; RenderPath='direct'; Motion=$true; PrepareAhead=$true }
& $measure @motion -RunId bistro-motion-next-01
& $measure @motion -RunId bistro-motion-end-next-01 -MotionEndTick 620
```

原始时序取自 `build/win_x64_release/ShowcasePerformance/tourcpu-m-*/`。画面对照和哈希见 `build/RenderQuality1212/tourcpu-m-comparison.json`、`tourcpu-m-full-comparison.json`、`tourcpu-published.json` 和 `tourcpu-m-final.json`。

## 已定位的成本

### 已验证的着色器优化

同一个 Release 程序 `0868EAAA0D41`、DX12、2560 × 1440、Hero、Deferred Direct。每项独立启动八次，参考版和候选版轮换先后顺序。每次先预热 60 帧，再取 300 帧。下表为四轮均值，计时单位为毫秒。每项均验证了两套着色器的程序和资源身份，四对中的每对都测到了改善。

| 场景 | GPU 工作 | 参考版 | 优化后 | 每对差值的中位数 |
| --- | --- | ---: | ---: | ---: |
| 客厅高画质 | 漫反射 GI 与镜面光追 | 30.828 | 23.794 | −7.108 |
| 客厅高画质 | Graphics 终端区间 | 34.563 | 27.555 | −7.077 |
| Bistro 实时 | 反射合成 | 2.995 | 2.579 | −0.417 |
| Bistro 实时 | Graphics 终端区间 | 15.085 | 14.690 | −0.398 |

同组的 SSR 追踪为 2.301 → 2.306 ms，四对中两对更快，不计为收益。主线程、常规队列和呈现时间仍须单独验证。

- 反射合成在进入循环前裁剪邻域，保留原始采样顺序，复用法线、粗糙度和反射层信息。未命中的邻居仍参与置信度分母。街景静止与移动各九帧、两条光照管线、客厅和汽车固定镜头均与原图逐像素相同。
- 光追先完整验证漫反射和透射两种材质响应，随后只传递当前命中实际使用的一种。射线载荷从 17 个 32 位值减为 14 个，保留原精度、反弹和采样数。连续读取 32 位三角形索引，保留 16 位路径。只对已归一到单周期的贴图坐标简化边界处理。参考 [NVIDIA 的 RTX 建议](https://developer.nvidia.com/blog/best-practices-for-using-nvidia-rtx-ray-tracing-updated/)。
- 在同一组着色器的独立四种子对照中，2603、9457、17389、42131 的画面、射线数、命中数和反射射线数分别完全相同。统计的反射射线已包含在总数内。先前环境采样实验仍是单独选项。
- 早期采样暴露了旧图退休回调可能提前读下一帧的问题。修复后每次封存独立绑定录制序号，在 GPU 完成之前禁止映射新槽。单队列探针从第一张图开始固定队列，禁用效果需要完整的空输入和未执行证据，缺失或跨帧的时间戳、无效位宽及读取失败均会拒绝本轮数据。失败的早期帧没有参加这次配对。

原始时间戳在 `ShowcaseGpuPasses/timing7-{gi,ssr}-{1..4}-{a,b}/`，每份报告包含驱动、分辨率、着色器和资源哈希。使用 `-DiagnosticShaderRoot` 可单独选择离线着色器目录。仅 `-TraceGpuPasses` 支持此选项，保持正式性能入口的资源闭包。每个 `--pair` 的参数依次是参考目录和候选目录，实际启动顺序由报告校验。

```powershell
$gpu = 'build/win_x64_release/ShowcaseGpuPasses'
$pairs = foreach ($i in 1..4) {
    '--pair'
    "$gpu/timing7-gi-$i-a"
    "$gpu/timing7-gi-$i-b"
}
python -B "$tools/compare_gpu_variants.py" @pairs --output build/gi-comparison.json
```

### 较早阶段的定位记录

- Bistro 早期对照程序 `F6FAD320B40F` 的 Deferred Direct 四轮共 1,200 个呈现间隔为 14.69 FPS，P95 为 79.44 ms。CPU 接受帧耗时平均 56.02 ms，GPU 终端跨度 22.14 ms。单纯提高 GPU 吞吐无法把这次测量压到 16.67 ms。
- `9DF582C931CF` 的单次 CPU 分段对照中，Bistro Direct 的主线程 Tick 从 10.34 ms 降至 7.61 ms。策略编译及实例准备从 7.28 ms 降至 5.53 ms，其中实例准备约 3.09 ms。阴影投影物绑定约 3.75 ms，不透明材质绑定约 3.74 ms。对应 `route4-trace-direct` 和 `route5-trace-direct`。这些是独立运行的均值，不能把差额全部归给某一处改动。
- `F23907A1B` 的 `cpu-pass03-bistro` 中，复用实例分组后，实例准备约 0.69 ms。按录制缓存阴影管线后，阴影投影物绑定约 2.79 ms。三个实景各自的 Deferred 和 Forward+ 画面均与对应的 Direct 提交参考图一致。
- `RenderPolicyFrameSummary` 只传递当前请求、通道、工作量、能力和执行结果。主线程工具读取 `policy.selectedPlan.packetReferenceCount`。逐包签名仍由渲染线程通过 `SceneRenderer::GetRenderPolicyDiagnostics()` 查看。帧序列中的 `packetReferenceBytes` 是源包表的逻辑字节数，不能算作每帧实测上传量。
- `6DA8929D1` 的独立 GraphicsOnly 诊断结果如下。单位为毫秒，均值覆盖 300 帧。各行只比较本行内的 GPU 工作，不能和上面的 CPU 窗口直接相减。

| 场景与原始 RunId | 图形队列终端均值 | 反射合成 | 屏幕空间追踪 | GTAO 水平线搜索 | GBuffer |
| --- | ---: | ---: | ---: | ---: | ---: |
| Bistro · `perf-pass02-bistro` | 15.74 | 3.16 | 2.28 | 1.58 | 1.82 |
| Northline · `perf-pass01-northline` | 5.92 | 1.13 | 0.63 | 0.63 | 0.36 |
| 客厅 · `perf-pass01-room` | 4.38 | 0.89 | 0.55 | 0.58 | 0.30 |

## 执行顺序与退出条件

### 1. 共享可见性准备，按 Pass 选择提交方式

场景提取产生一份带稳定身份的绘制包。策略编译根据视图、设备、管线和资源就绪情况决定 Depth 与 Opaque 的提交方式。Shadow 以光源视野决定投影物，透明排序、风动速度和光追实例各自保留依赖。所有路径共用表面属性和材质编码。技术参考为 [Epic 的网格绘制管线](https://dev.epicgames.com/documentation/unreal-engine/mesh-drawing-pipeline-in-unreal-engine?lang=en-US) 和 [Khronos 的间接绘制与 GPU 剔除](https://docs.vulkan.org/samples/latest/samples/performance/multi_draw_indirect/README.html)。

- 复用已封存的网格数据。每帧重新核对 Direct、GPU 和跳过项的完整分区。实例分组只在通过校验的有序输入、资产身份、布局、模式和通道一致时复用，替换为当帧完整包 ID。相机移动但某一路输入未变时也能命中。旧图不能读到新帧的可变数据。
- 单个录制期间缓存已成功持有的阴影 PSO，区分偏移、投影方向、材质、蒙皮、绕序和实例化。保留每个网格及纹理的实际有效性检查。下一步评估持久描述符索引和材质参数表前，先看每帧相同绑定重建的次数和对应 CPU 时间。[NVIDIA 描述符建议](https://developer.nvidia.com/blog/advanced-api-performance-descriptors/)
- 单独衡量主线程更新、渲染线程和呈现等待。下一阶段的吞吐实验最多允许主线程领先一帧，只有前一帧已满足场景修订且无法再被替换才放行。每帧保留提交、呈现与丢弃回执。截图、资格测试和基准维持精确等待。独立录制按照图依赖划分任务，优先让耗时足够长的任务并行。[NVIDIA 命令录制建议](https://developer.nvidia.com/blog/advanced-api-performance-command-buffers/)

### 2. 先减少无效反射工作，再评估压缩带宽

- SSR 首先缩紧滤波窗口并复用已读取的法线与粗糙度。整窗没有命中时才可跳过完整合成核。单个未命中的采样仍可能参与置信度分母，不能逐点随意删除。保留探针优先级、屏幕边缘过渡和曝光语义。重点看 Bistro 玻璃、Northline 车漆、客厅地板和峡谷水面。
- 保留 High 采样数，先量化滑动窗口中的时间与画面，再考虑按 Tile 分类或计算着色器共享引导数据。GTAO 依次检查水平线搜索、双边滤波和时域回读。任何降采样试验都要独立做移动和遮挡解除对照。
- 在原生 2K 下，当前 Deferred 四张 GBuffer 每次全屏写入约 70.31 MiB，启用反射的 Forward+ 六张颜色附件约 140.63 MiB。按格式和像素数估算的逻辑字节量不包含压缩、缓存或重复覆盖。需要硬件计数器确认受带宽限制，再考虑紧凑法线、按需输出、瞬态别名或合并后处理。保留色彩空间、材质身份以及未锐化的 TAA 历史。

### 3. 视锥之后的遮挡、分区光照和阴影缓存

- 遮挡先按 [M3/M7 专项](UPGRADE_PLAN.zh-CN.md#按路径优化与物体遮挡剔除) 建证据。Forward+ 可利用当帧深度，Deferred 需单独确认只包含本通道的深度收益。透明、反射、阴影和 GI 各自处理屏外贡献。
- 聚光灯先排除距离与光锥之外的像素，再评估采样阴影。统计每分区实际灯数、列表溢出和无效采样。若聚光灯分区过宽，再由球体粗筛增加保守圆锥判断。严禁截断灯光列表换取速度。
- 静态局部阴影可按灯和投影页复用，失效源包括光源矩阵、投影物变换、蒙皮、风、透明裁剪、纹理代际、图集重排和设备恢复。缓存跨帧存活必须服从实际 GPU 完成值。先测静态局部灯，再决定是否引入虚拟页表。[Epic 虚拟阴影缓存](https://dev.epicgames.com/documentation/en-us/unreal-engine/virtual-shadow-maps-in-unreal-engine)

### 4. 高密度几何与动态间接光

| 方向 | 启动条件 | 第一个可验收实现 | 不能丢失的功能 |
| --- | --- | --- | --- |
| 分层几何簇 | 物体级遮挡后，细小三角、不可见簇或带宽仍显著主导几何阶段 | 在 Cook 时给高密度静态岩石生成簇、父级简化和屏幕误差。先让整棵层次常驻，用 GPU 选簇及间接命令和完整网格对照 | 相邻边界、材质分段、负缩放、阴影和 RT 几何一致。植被、蒙皮、透明保留已有路径 |
| 动态间接光 | 静态探针对移动光源、屏外遮挡和空间切换的误差显著 | 以客厅和 Northline 检修灯为对照，结合屏幕追踪、可用的 RT 离屏查询和按变化刷新辐照度缓存。分开漫反射与镜面历史 | 固定曝光、四组种子、窗框与地板区域同时评估。切镜、无效历史、未呈现帧和资源代际变化不能污染历史。明确要求 RT 的档位仍须实际执行 |

上表分别参考 [Nanite 的分层几何簇](https://dev.epicgames.com/documentation/en-us/unreal-engine/nanite-virtualized-geometry-in-unreal-engine) 和 [Lumen 的多级追踪与表面缓存](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-technical-details-in-unreal-engine)。当前已有静态探针、SSR 和 RTGI 实验。分层几何簇及动态表面缓存仍需按上表验证。未经实测的方案不能提升为默认路径。
