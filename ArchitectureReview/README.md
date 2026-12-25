# RenderVerseX　架构审核

**2026-12-19 审查基线 · 2026-12-25 实施进度**

[当前路线图](OptimizationPlan.md) · [各阶段实测与取舍](OptimizationProgress.md) · [Northline RGB 单反弹](G28.md) · [多接收面实测](G291.md) · [切换布局与误差分区](G291.html)

[G2.9.2 推车遮挡与显露](G292.md) · [逐帧检查命中区域与回退](G292.html)

已完成 F1.1 至 G2.8 本地分组收尾，随后验证多接收面和真实推车遮挡。已修正光追上传数据的跨帧覆盖。已在 [G2.9.3](G293.md) 区分普通混合覆盖和薄透射，可[逐条查看 12 条真实射线](G293.html)。[G2.9.4](G294.md) 已检查局部失效并验证[精确回位复用](G294.html)。[整帧预算](G295.md)和[逐帧曲线](G295.html)已完成。[接入评审](G210.md)建议保留独立实验，光照原型保留独立开关与逐像素参考。

[N0 几何归因](N0.md) · [从实机画面查看岩体、节点与阴影](N0.html) · [N0.1 索引重排](N01.md)。已修复显式局部访问后整资源状态转换丢失的问题。重排降低顶点调用，但全通道像素未完全一致，产品保留原序。

[N1 几何取舍](N1.md) · [漫游逐帧对照与 LOD 深度邻域](N1.html)。26 方向细化在每次漫游少画 601 个实例，尚未稳定改善整帧。保留原始路径，下一步优先检查速度通道的材质常量分配。

[F1 版本收尾与异常复核](F1ReleaseReview.md) · [实施记录与逐轮结果](OptimizationProgress.md) · [本机交互实测页](../build/RenderQuality1219/OptimizationEvidence.html)

以下审查记录保留当时的反例、行号和状态。修正范围、对照组和未通过结果以实施记录为准。本机实测页随验证产物保存，离开本机可直接阅读 Markdown。

[打开离线可视化报告](ArchitectureReport.html)　/　[看前十项证据](TechnicalDebt.md)　/　[看迁移顺序](Roadmap.md)

## 总体优化方案

[六阶段总排程与技术选型](OptimizationPlan.md) · [交互路线图、帧时间与预算试算](OptimizationPlan.html)

先处理跨帧正确性和主机交接。新能力用两条独立路线验证。Lumen 方向从单灯漫反射参考和带可见性的动态探针开始，Nanite 方向先验证普通 LOD 与对象级遮挡，再用峡谷 211 号岩体比较常驻簇。总方案给出适用条件、晋级证据和停止条件。首轮实现和受控试验另见上方实施记录。

## 渲染框架专项

[渲染优化清单](RenderingOptimizationChecklist.md) · [框架专项正文](RenderingFramework.md) · [时序与性能交互图](ArchitectureReport.html#rendering)

[效果评估交互页](RenderingEffects.html) · [21 项效果实现与优化](RenderingEffects.md)。按场景查看 GPU 成本、成对实验、画质观察位置与源码。另列 M 版普通队列的静态和漫游结果。

建议优先处理场景变更日志过早回收和窗口代际错配。两者都能在真实 CPU 路径配合受控消费者复现。另列 Vulkan 部分提交风险、RenderGraph 诊断重复分配、Direct 与 GI 的演进选择。新增 7,500 个历史间隔与首轮分开统计。后续专项使用既有测试时，Git 忽略的 RenderVerseX.log 追加了 8 行。

## 首轮全引擎结论

**保留现有 Runtime、ECS 和 RenderGraph 架构。优先修复跨场景身份错误和已受理操作无法结束的问题。** 清单分层清晰，现有三份 Windows 配置的实际链接图均无环。引擎已经能区分模拟、可靠场景更新、可替换视图和 GPU 退役。薄弱点在组合处，尤其是把一个局部句柄当作完整身份，或在改变所有权时遗失旧请求的终态。

第一项建议选 **R01**。用 A、B 两个新场景即可观察 B 的合法缓冲把 A 的创建回执解析成 B 的同号实体并写入。修正范围小，有正反对照，不涉及 GPU 或资源重构。随后处理 R02。一个普通实体用默认销毁命令请求 511 的确认掩码，在组合夹具中推进 32 次仅获得 3，实体仍在等待。

性能方面，批量创建的二次查找已由实际插桩计数确认。Bistro 漫游的历史提前准备组虽然合并为 68.54 FPS、P95 16.18 ms，第三轮仍达到 17.58 ms，四轮只通过三轮。没有足够证据切换默认绘制路径或宣称当前源码达到稳定 60 FPS。

## 阅读导航

|问题|建议阅读|
|---|---|
|系统的所有者是谁，为什么这样分层|[01 现有架构与十项保留设计](Architecture.md)|
|哪些是真实依赖，哪些只是允许关系|[02 依赖分析与 47 模块邻接表](Dependencies.md)|
|一帧、一次加载和一次退出如何完成|[03 运行流程与生命周期](RuntimeFlow.md)|
|各功能接入多深，历史性能如何解读|[04 模块专项与 6,000 个呈现间隔](ModuleReview.md)|
|哪些问题已实际复现，反例是什么|[05 技术债、命令、预期和源码](TechnicalDebt.md)|
|替代方案、兼容性、内存及编译成本怎么权衡|[06 逐项方案比较](Recommendations.md)|
|同意实施之后先做什么|[07 路线图、依赖与验收](Roadmap.md)|
|怎样按模块、等级、成本筛选，获取探针|[离线交互版](ArchitectureReport.html) · [证据包](ArchitectureReport.html#evidence)|

## 优先解决的十项

排序综合后果、可触发条件、现有对照与修复面。P0 代表已定位的正确性、稳定性、资源或验收真实性问题。它不表示十项都已在出货环境自然发生。R08 只有接口级触发证据。R10 证明了配置与声明错配，未测实际画质。其余 P1–P3 含性能实测、接口约束和待测机会。

|编号|问题|起查模块|成本|证据|
|---|---|---|---|---|
|[R01](TechnicalDebt.md#r01)|跨场景创建回执写入同号实体|Scene|低|已复现|
|[R02](TechnicalDebt.md#r02)|销毁需要的确认无人负责|Scene|中|已复现|
|[R03](TechnicalDebt.md#r03)|同键重获使旧闭包回执失去终态|ResourceRuntime|中|已复现|
|[R04](TechnicalDebt.md#r04)|旧 GPU 代退役时新建请求丢失|ResourceRuntime|高|已复现|
|[R05](TechnicalDebt.md#r05)|连续销毁让先请求的 World 等不到排空|Engine|中|已复现|
|[R06](TechnicalDebt.md#r06)|天空盒直接替换漏掉已登记的退役证明|RenderExtraction|中|已复现|
|[R07](TechnicalDebt.md#r07)|初始化抛异常绕过作业池回滚|Engine|中|已复现|
|[R08](TechnicalDebt.md#r08)|Ref 重置到同一对象时提前析构|Core|低|析构探针|
|[R09](TechnicalDebt.md#r09)|任务失败被吞掉或使图停在未完成|Core|中|已复现|
|[R10](TechnicalDebt.md#r10)|Shipping 报告的 Low 与解析出的 Medium 不一致|Tests|中|配置探针|

## 低风险起点与演进方向

- 用现有拒绝码验证 Scene 来源，同步补同场景延迟引用正例。用析构计数锁住 Ref 同址重置。两处都能从公共入口写测试。
- 在排空诊断中显示所缺确认方、旧 closure generation、当前 active 和待处理 World。先暴露真实等待原因，不代替持有方完成确认。
- 在调用侧显式传递获准的软件设备开关，检查实际子进程和回执。Shipping 报告先加负例，再纠正配置与实效取值。专用硬件验证保留严格断言。
- 中期将租约重获、GPU 新建、实体销毁和 World 调度的成功或失败集中到各自持有者。长期依据 trace 决定容量复用、访问粒度与渲染准备优化。保留可复现的 Direct 参考和按场景分组的比较。

## 快照与边界

- 分支 `codex/runtime-architecture-validation`，HEAD `5bb6479a8c8a36f6ae6fd633d8a277ae1a4d6258`。开始时跟踪文件 373 处修改、1 个删除，未跟踪文件 601 个。包括正在进行的图形和样例工作。未把 HEAD 当作当前源码。
- 初次调查的工作树摘要为 `4d63b99a29660bd0e9870f2c631d451902c1e54ac019776ad51d8b2f1bc746e0`。`topology.py tree` 对 `git ls-files -cz --others --exclude-standard` 的 3,096 条路径按字节排序，排除本目录。逐项输入路径、NUL 与文件 SHA-256 原始字节或 missing。它是审查用摘要，与项目官方 Build Truth 回执分开。
- 审查期间观察到并行写入，涉及 Render 的帧策略、录制上下文和相关测试、性能脚本及任务台账。12 月 19 日 17:43 复核得到 `807aff649223e3686e30784d532220d042c741e8c7b9c3f0b4e451cd8507c8ec`。三份 inventory 哈希和包含图统计未变。已按新行号更新 R18，单独记录关键文件摘要并复跑证据包。初次实验不追溯绑定到后续摘要。17:46 后还观察到渲染计时、线程平台与 SampleRunner 相关写入，工作树持续变化。17:49 以 SampleRunner.cpp 摘要前缀 104DC8826EFC 重编时序探针，四项关键结果未变。判断证据是否仍适用时，优先比对 ZIP 中 observations/snapshot.sha256 的首轮引用文件及相关依赖。渲染专项另见 render-source.sha256。
- `init.ps1 -Mode Inspect` 显示控制面有效，`gfx-24` 活跃，`context_mismatch / ready_unverified`。本次只写报告。没有修改业务源码、项目测试、任务状态、项目构建树或历史会话，未执行重构或新增提交。
- 八个独立专项及复核角色参与。主审重新运行列入结论的关键探针，核对代码、测试和历史工件。跨模块 C++ 探针使用当前关键源文件、现有 Release 库与可控夹具。没有重新构建完整产品、启动真实样例、运行全量 Debug / Shipping 或任何原生后端资格测试。测试通过的含义请先看 [证据说明](TechnicalDebt.md)。
- HTML 内置样式、脚本、图、代码片段和可下载源码包，不使用 CDN。移动单个文件仍可交互阅读。跳转仓库源码和 Markdown 需要保留原目录结构。
