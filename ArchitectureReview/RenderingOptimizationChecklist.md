# RenderVerseX 渲染优化清单

[总体优化方案](OptimizationPlan.md) · [按场景看效果成本](RenderingEffects.html) · [21 项效果评估](RenderingEffects.md) · [渲染框架专项](RenderingFramework.md) · [全引擎问题](TechnicalDebt.md)

**收尾记录**　[C5 验收和两类现场异常](F1ReleaseReview.md)。下列首轮勾选按当时范围保留。Vulkan 已补受控故障验证，实际设备丢失仍需单独验证。

**首轮进展**　[按程序版本查看测试、失败与复测](OptimizationProgress.md)。已完成 01、02、04、06、07、08 的首轮实现或对照。05 已复现并定位 CPU 长尾，串行全程还需推进。03 仍需原生故障注入。

勾选表示本轮约定范围已验证。完整产品资格、跨平台覆盖和新技术晋级仍须分别证明。下面保留提出任务时的基线与验收标准。

## P0　先保证每一帧都能正确收尾

- [x] **01　按已确认的呈现回执回收场景日志**　中 · [F1，受控复现](RenderingFramework.md#f1)
  `RenderThreadRuntime / RenderSceneDatabase / RenderScene`。分开提交进度与日志回收进度。按同一数据库实际确认的修订推进，给长期未呈现的积压设置上限和恢复路径。
  **验收**　修订 1 已呈现、2 已提交但未呈现，重试 2 或直接合并到 3 都能生成连续凭证。再呈现同修订时不重复记账，无需全量重置。覆盖首次失败、连续失败和数据库切换。

- [x] **02　阻止 Resize 前后的帧送到错误表面**　中 · [F2，受控复现](RenderingFramework.md#f2)
  `RenderThreadRuntime / RenderSubsystem`。消费前核对代际与尺寸。旧包丢弃，等待已受理切换的未来包只留最新一个。保留可靠场景增量。
  **验收**　在取控制消息与取帧之间插入 G2 resize，G2 包不能交给 G1。再测 G2 被 G3 合并、旧代高序包、最小化恢复与精确捕获。更新现有兼容用例并做 DX12、Vulkan 原生验证。

- [ ] **03　验证 Vulkan 部分提交失败的释放顺序**　高 · [F3，模型风险](RenderingFramework.md#f3)
  `VulkanCommandContext / VulkanDevice / RenderContext`。分别注入首批失败、后批普通错误、排空失败和真实设备丢失。独立队列与共享队列都要覆盖。
  **验收**　记录已提交批次、排空结果及命令缓冲、信号量、图租约的最后释放时间。未确认排空或设备丢失时仍有明确持有者。若复现早释，先修异常路径，正常帧不新增全局等待。

## P1　优先降低 CPU 尾帧

- [x] **04　固定可重复的性能基准**　低 · [F4](RenderingFramework.md#f4)
  同一可执行文件、shader、资源、驱动、相机和 Tick 范围内轮换 A/B 顺序。记录逐轮 FPS、P95、CPU 分段、GPU 终端跨度、上传量和峰值驻留。普通运行与带跟踪运行分开。
  **验收**　先做同版本复测，保留所有失败轮次。逐 Tick 对齐 `work` 和 `submission`，若正好在优化提交量，另记录差异原因和逐帧画面。不能解释的负载变化先排除。

- [ ] **05　定位串行漫游尾帧，保护静态 Hero 回归结果**　低 · 依赖 04
  用同一组镜头分别看宿主等待、渲染线程运行与等待、构图、录制、提交和 Present。记录线程调度策略是否触发与实际采样类别。不要用单次 trace 推断普通运行的核分布。
  **验收**　能解释最慢 5% 帧主要增加在哪个区间。L 版 Hero 曾有一轮越线，M 版已通过四轮。若差异落在基准波动内，不据此改调度策略。

- [x] **06　同帧少建一次完整 RenderGraph 诊断**　中 · 依赖 04 · [F5](RenderingFramework.md#f5)
  `SceneRenderer::RefreshFrameDiagnostics / RefreshSubmissionQualifiedFrameDiagnostics`。先分别计时录制后和提交后刷新，再试验复用不变部分、只更新回执及实际执行信息。
  **验收**　对照完整诊断、失败帧和异步工具读取，不能串帧。记录普通堆申请次数、字节、CPU P95 与驻留峰值。若只改善合成计数而真实场景无稳定收益，停止扩大改动。

- [x] **07　让队列规划直接读取必需字段**　中 · 依赖 06 的计数与等价测试
  `RenderGraph / RenderGraphExecutor`。调度读取执行顺序、裁剪状态、物理队列和前置依赖，避免为此先复制全部名称、用法和反向边。
  **验收**　核对批次顺序、同步原因、导入资源所有权移交、同队列顺序、终端汇合和诊断输出。先测固定 16 个有效 Pass、改变裁剪数，再测真实多队列帧。

- [x] **08　减少移动视角下的绘制计划复制**　中 · 依赖 04、05 · [F6](RenderingFramework.md#f6)
  `SceneDrawPreparation / RenderDrawPlan / FramePolicyCompiler`。已有相机重投影与实例分组复用。下一步只共享稳定身份、分类和顺序，逐帧更新深度、可见位及变化的验证信息。
  **验收**　统计复制字节和准备耗时。透明顺序、同深度遮挡、相机切换、资源换代、抖动和裁剪边缘均与 Direct 对照一致，旧包占用不无限增长。

- [ ] **09　验证刚体 GBuffer 常量页能否跨帧复用**　高 · 依赖 04、05，与 08 分开测
  `OpaquePass / ObjectConstantBindings`。先用编译后 shader 反射核对真实排列，再试验缩小常量页失效条件。保留 velocity 的前帧矩阵、蒙皮、风和在飞页保护。
  **验收**　上传字节和 CPU 成本下降，运动矢量、TAA、切镜与画面无回退。若真实排列仍消费旧矩阵或破坏生命周期，保留当前策略。

## P2　减少功能扩展时的重复接线

- [ ] **10　共用水面输入校验**　低 · [F7](RenderingFramework.md#f7)
  合并 Forward、Deferred 两份 `BuildWaterSurfaceRecordInput` 的公共投影，各自保留插入位置。**验收**　关水时薄片透射、软粒子仍有正确深度；同时开启时共享副本只生成一次，HDR 与曝光来源一致。
- [ ] **11　收拢漫反射 GI 的历史与提交责任**　中 · [F7](RenderingFramework.md#f7)
  集中处理准备、提交、取消与呈现确认。**验收**　GI 合成先于反射，关闭时原样传递颜色，未呈现帧不提交历史。只有出现第二个消费者或能删掉现有多处专用接线时，再考虑独立 Feature。

## P3　有证据再启动

- [ ] **12　比较 GPU Driven、遮挡与阴影缓存的实际净收益**　高 · 一次只选一个方向
  先确认 GPU 关键路径和相应 Pass 成本。候选数非零、反射 Hi-Z 可用、draw call 下降均不能单独证明值得切换。逐场景与 Direct 对照，检查画面、排序、上传、显存和 CPU/GPU 帧时间。
- [ ] **13　评估录制头文件的增量编译成本**　低 · [R18](TechnicalDebt.md#r18)
  对同一处诊断改动比较重编目标、编译耗时和峰值内存。只有能去掉真实包含依赖时才拆分，录制热路径不新增虚调用或分配。

## 分效果实验清单

以下按场景选取，沿用 04 的可比性要求。具体实现、原始 Pass、备选方案和画质验收见 [效果评估](RenderingEffects.md)。优先级反映下一步验证价值。先核对当前版本，避免把旧机位耗时当作今天能直接节省的时间。

- [ ] **14　P1 · 客厅电影档**　[GI 与镜面追踪](RenderingEffects.md#e01) 按四种子、固定曝光比较达到同等误差的射线预算。已有环境 MIS 的地板与窗框噪声变化方向相反。以噪声、亮度偏差、显露和切镜共同验收。
- [ ] **15　P1 · Bistro 与车站**　分别量 [SSR 追踪和合成](RenderingEffects.md#e02)、[GTAO 搜索与滤波](RenderingEffects.md#e03)。先试整块无贡献判断，再单独评估引导数据复用。保留置信度分母、设备深度与历史拒绝。
- [ ] **16　P1 · 材质与光照**　[表面与 GBuffer](RenderingEffects.md#e04) 核对前向着色、深度预通道和附件带宽。分离 [光源分簇](RenderingEffects.md#e10) 的 CPU 建表和 GPU 阴影采样，未测到瓶颈时不改变布局。
- [ ] **17　P1 · 运动与透明**　依赖 01、02。联合检查 [TAA 与速度](RenderingEffects.md#e05)、[薄透射和 WBOIT](RenderingEffects.md#e07)。保留当前视图排序，使用静止九帧、移动、切镜和遮挡解除验证细线、玻璃与高光。
- [ ] **18　P1 · 雨后峡谷**　将 [植被与地形](RenderingEffects.md#e06) 从总表面着色中分离，量树冠过绘、LOD 和风动速度。再看 [级联投影](RenderingEffects.md#e09)、[体积雾](RenderingEffects.md#e15) 和 [河岸漏色](RenderingEffects.md#e16)，保留离屏投影物与上一呈现帧风动身份。
- [ ] **19　P2 · 阴影与探针**　先测 [局部阴影页](RenderingEffects.md#e08) 的稳定比例与真实显存代价，再决定是否缓存。[局部反射](RenderingEffects.md#e11) 与 [烘焙辐照度](RenderingEffects.md#e12) 单独验证。普通 [RT 反射](RenderingEffects.md#e13) 和 [RT 阴影](RenderingEffects.md#e14) 另采样，不借用客厅 GI 的计时。
- [ ] **20　P2 · 水面与粒子**　配合 10 验证 [通用水面与河带](RenderingEffects.md#e16) 的前景遮挡。对 [烟火扭曲](RenderingEffects.md#e17) 计入位移边缘和域外 HDR 保留，不能只缩小裁剪区。
- [ ] **21　P3 · 低成本与缺口**　[Bloom](RenderingEffects.md#e18)、[曝光与色调映射](RenderingEffects.md#e19)、[Toon](RenderingEffects.md#e20) 先做针对性画质对照。[贴花、景深、运动模糊和大气 LUT](RenderingEffects.md#e21) 先确定接入需要，未执行的路径不计节省量。

## 已核对的基线与停止条件

**M 版补充**　同一程序 `4F8CC475C148`，DX12 2K、Deferred Direct、Tick 61–360，静态 Hero、Street 和提前准备漫游均 4/4 达标，最差轮 P95 分别为 15.7084、14.9513、14.8001 ms。串行漫游 2/4，最差轮 P95 17.5138 ms。提前准备复测和延长窗也各通过 4/4。延长串行 0/4，最差轮 P95 21.9668 ms。见[七组基线与版本限制](OptimizationPlan.html#perf)。

**L 版历史对照**

2026-12-19 核对已有 Release 程序 `BDC614EBF307` 的 Bistro 记录。DX12、2560×1440、Realtime、Deferred、Direct、RTX 4070 Ti。每组 4 轮，先预热 60 Tick。门槛为**每轮**平均 ≥60 FPS 且呈现间隔 P95 ≤16.67 ms。下表两列极值分别取各轮最小和最大，可能来自不同轮。

|模式|测量 Tick|最低轮均 FPS|最差轮 P95（ms）|通过|处理|
|---|---|---:|---:|---:|---|
|提前准备 · tour|61–360|76.18|13.9828|4/4|回归保护|
|提前准备 · confirm|61–360|76.02|14.2537|4/4|回归保护|
|提前准备 · tour-full|61–620|75.89|14.1763|4/4|回归保护|
|串行 · serial|61–360|63.31|16.9394|1/4|执行 05|
|串行 · serial-full|61–620|63.58|16.8031|1/4|执行 05|
|静态 Hero|61–360|64.96|16.6816|3/4|重复测量超预算轮|
|静态 Street|61–360|73.57|14.9225|4/4|回归保护|

数据源为 `build/win_x64_release/ShowcasePerformance/tourcpu-l-*/summary.json` 及各轮 `frames.json`。逐轮核对帧文件哈希、Tick 范围、相邻呈现间隔与预算结果。只代表所列二进制和窗口，未覆盖整条路线的画质或其他后端。

- **保护已有收益**　提前准备三组共 12/12 轮达标。先保持这条路径，串行作为独立对照。L 版提前准备标准组构图、编译、录制分别约 3.63、0.38、4.21 ms，优先测量构图与录制。暂缓跨帧复用整张可执行图。
- **保留现有调度策略作为对照**　当前 [SampleRunner](../Samples/Common/Private/SampleRunner.cpp#L6681) 和 [RenderSubsystem](../Source/Runtime/Render/Private/RenderSubsystem.cpp#L401) 已接入预算触发的性能核偏好。`tourcpu-l-worker-study.json` 的 4 对诊断中，强制性能核的平均呈现间隔没有一对更短，不能用它证明强制绑核能提速。
- **扩展到真实场景再定默认值**　Bistro 验证后，分别用其他展示场景覆盖透明、植被风、阴影和时序历史。保留原尺寸基准与明确的后端范围。画面或回执错误、出现提前释放、收益无法重复，均不切换默认路径。

[专项复跑说明](RenderingFramework.md) · [验证阶梯](Roadmap.md) · [全引擎导航](README.md)
