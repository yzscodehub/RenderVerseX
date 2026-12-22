# 07　建议实施顺序与验收

[总览](README.md) · [总体优化方案](OptimizationPlan.md) · [方案取舍](Recommendations.md) · [反例与复跑](TechnicalDebt.md) · [交互报告](ArchitectureReport.html)

本页保留首轮 R01–R18 的具体迁移与验证步骤。跨框架、效果和新技术的实施顺序见[六阶段排程](OptimizationPlan.html#stages)，同一项只安排一次。

**本次只完成分析。以下是获得授权之后的工作建议。** 未改变 `gfx-24`、现有应用、验证配置或性能默认值。现阶段最小有价值的改动是 R01 的来源检查。一次修正一个可独立反驳的行为，避免把机制迁移和性能优化放进同一个结果。

## 依赖图

```text
复现与独立基线
  ├─ R01 场景身份 ───┬─ R02 域准入及真实回收 ──────┐
  │                  └─ R12 事务索引（独立测量）    │
  ├─ R03 旧闭包终态 ─── R04 新代待建 ──────────────┤
  ├─ R06 天空替换 ─────────────────────────────────┴→ R05 跨 World 组合验收
  ├─ R07 启动撤销     R08 引用寿命     R09 任务终态（分别评审）
  ├─ R10 画质真实性   R16 软件许可     R17 硬件选择 → 恢复可信验证环境
  └─ R11 等待目标 ───── R13 匹配场景基线 → 单变量优化 → 后端复验
         R14 取消重请求与 R03/R04 共用资源准入代码，串行集成
         R15 事件顺序先盘点订阅者，R18 仅在编译数据支持时试点
```

箭头表示建议顺序或组合验收依赖。R05 的调度单测可以先做，完整场景关闭要等 R02、R03、R04、R06 的确认方能收敛。R12 可以先测，正式替换索引要沿用 R01 确立的身份语义。没有证据要求将所有改动绑成一个大版本。

## 阶段与停止条件

|阶段|负责范围与交付|通过条件|回退与停止|
|---|---|---|---|
|0 · 固定可复现基线|由协调者记录源码摘要、依赖库、选定 preset 与目标。把本报告的反例转为断言期望行为的正式用例。|旧实现能触发反例，正对照稳定。新构建与现有历史成绩分目录，明确何时只能用假 transport。|若现行版本不再复现，先找差异并移出修复队列。|
|1 · 快速阻止错误结果|Scene 回执 R01、Core 引用 R08、Shipping 证据 R10。配置验证 R16、R17 可独立推进。|跨 Scene 零误写，同址不提前析构，画质不一致被拒，软硬件测试清单准确且专用集非空。|不放松原有负例或默认硬件要求。公共头先核对依赖面。|
|2 · 让所有已受理操作有终点|R02、R03、R06 可分清所有者后独立验证。R04 紧随闭包语义，R05 最后联合验证。|普通与功能实体回收、连续换环境、A/B/C 多 World、同键新旧代、重复取消均有精确终态，旧代永远不能删除新代。|观察到提前释放、陈旧句柄命中、未呈现历史被提交或工作被遗弃即停止。不得用全域代签、全局清缓存或强制 WaitIdle 隐藏失败。|
|3 · 统一失败结果|R07、R09、R11 分模块推进。R14 等资源组稳定后再合并，R15 单独记录行为兼容性。|异常与返回失败均收尾。并行批次彻底结束，图可终止。只有实际接收的帧进入精确等待，取消重试和回调顺序可预测。|若宿主行为变化，保留原入口或明确迁移窗口。不能把全部等待降为 ≥。|
|4 · 在固定负载下优化|R12 事务查找与 R13 渲染分开。R18 先做同一编辑的编译对照。|规模计数线性、事务结果和回滚一致。每个图形候选均保留可关闭选项、视觉证据和逐轮原始数据。|若只改善单次平均、未满足逐轮条件、增加不可解释显存或破坏历史连续性，不改默认值。|
|5 · 中长期|针对真正出现的第二种实现扩展 Adapter。按真实追踪决定是否细化图依赖、容量复用或跨 World 资源预算。|两个调用场景都能通过相同的外部接口测试，调用方无需自行拼接代际或先后规则。|没有实际消费者或可量化收益则保留现状。|

## 验证阶梯

下列命令供后续授权实施使用。正式验收必须把实际命令、配置、提交、源码摘要、清单、JUnit 和回执归入当时的工作项。当前预检为 ready_unverified，已有回执与默认上下文不匹配。

1. 先用 [TechnicalDebt.md](TechnicalDebt.md) 的隔离命令区分真实问题与旧构建差异。将复现断言反转成正确性要求，禁止把“复现通过”复制成修复通过。
2. 在经授权、与当时工作项匹配的构建树做目标和测试。例如 R01、R02 的候选用例可先这样验证。运行前按当前清单确认这些目标，核对每个预期测试都出现在 inventory，正则只命中一项不能证明其他用例也运行了。

```powershell
cmake --build --preset win_x64_debug --target EcsSceneOrchestrationValidation EcsWorldRuntimeCompositionValidation EcsCleanupValidation
ctest --test-dir build/win_x64_debug -C Debug -N -R 'Ecs(SceneOrchestration|WorldRuntimeComposition|Cleanup)Validation'
ctest --test-dir build/win_x64_debug -C Debug --no-tests=error --output-on-failure -R 'Ecs(SceneOrchestration|WorldRuntimeComposition|Cleanup)Validation'
```

3. 修改公共接口或策略需要 `pwsh -NoProfile -ExecutionPolicy Bypass -File .\init.ps1 -Mode Verify` 的 Architecture 必需套件。跨模块、渲染和后端按 `Docs/build-truth.md` 升级。Windows 已配置树的命令示例如下，不带 Fresh。

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File Scripts/run_build_truth.ps1 -ConfigurePreset win_x64_debug -BuildPreset win_x64_debug -LaneTestPresets "win_x64_debug_architecture,win_x64_debug_unit,win_x64_debug_integration,win_x64_debug_native" -BuildDir build/win_x64_debug -Configuration Debug -BaseRef master -RequiredNativeBackend DX12
```

4. 使用 Linux Vulkan 与 TSAN、macOS Metal、DX11/OpenGL 兼容范围验证各自契约。软件适配器只用在明确允许的任务，不能承接 DXR 硬件资格。Shipping 必须按 `Docs/shipping-validation.md` 完整跑 host cook、产品和 consumer 闭包、动态库表、真实呈现/退出和报告一致性。
5. 场景默认 2560×1440，保留旧 golden 的原尺寸。Bistro Street、Hero、确定性漫游分开。比较相同资产、可执行版本、设备、相机、曝光、后端和提交路径。交错执行对照与候选，4 轮各预热 60、测 300，使用原生相邻 Present 间隔。把单独 trace 的图构建、编译、录制、等待、上传、峰值驻留与普通运行原始数据分开归档。全场景及各后端资格不能由单次 DX12 结果替代。

## 评审分工建议

- Scene 负责来源和片段接纳，World 负责声明参与的确认方，Engine 负责调度。保持一次变更只有一个所有者，跨模块测试由独立复核者执行。
- ResourceManager 负责请求与 CPU 闭包终态，ResourceSubsystem 负责待上传的意图，Render 负责精确设备句柄和完成点。先书面约定迟到回调、代际和错误结果，再并行实现互不重叠的文件。
- 结构验证、场景功能和性能采样分开。共享 build tree 的写入串行。各阶段的合并依赖新快照复核，不能沿用本次静态审查代替后续 diff 审核。
