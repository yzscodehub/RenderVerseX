# 05　技术债与反例记录

[总览](README.md) · [方案比较](Recommendations.md) · [离线检索](ArchitectureReport.html#findings) · [下载探针源码](ArchitectureReport.html#evidence)

**审核意图**　验证实际架构能否维持场景隔离、数据一致、异步操作收敛、呈现与设备寿命，以及工程证据真实性。以当前磁盘为准。旧会话的候选项须经反例与对照，不能由历史叙述直接升格为现存缺陷。

## 证据如何复跑

在离线 HTML 的“证据包”下载 ZIP 到仓库外，解压至临时目录。以下均从项目根运行。若选择不同目录，替换 `$p`。证据包只含可读源码、说明与文本记录。建议先查阅 `probe.py` 中的本机 VS 和 SDK 路径。依赖已有 `build/win_x64_release` 的 vcpkg、库和测试 vcxproj。画质探针另需 PATH 上的 g++ 与已有 Debug include。生成物落在解压目录。没有网络安装、产品构建或修改源码步骤。

```powershell
$p = Join-Path $env:TEMP 'rvx-audit-1219'
py -3 -B "$p/topology.py" tree
py -3 -B "$p/audit.py" scene cleanup gateway res cancel init ref core transaction adapter quality
pwsh -NoProfile -ExecutionPolicy Bypass -File "$p/run.ps1" -Probe runtime
py -3 -B "$p/probe-nightly-rtgi.py" .
py -3 -B "$p/perf.py"
py -3 -B "$p/topology.py" includes
```

- **复现成功**　部分测试断言旧行为存在，所以 gtest 的 PASS 表示观察到反例。转为正式回归时必须按下文期望断言。Ref 见证子进程退出 7，包装器识别这一主动停止。图任务探针检查线程池已排空后的状态，不无限等待。R08 以析构见证和主动退出 7 为复现条件，正常返回会标记未复现。R09、R15 和计数类输出要逐项比对下文，汇总码仅表示命令执行状态。
- **隔离范围**　独立审核使用共享只读源码与不同临时输出目录。没有创建额外 Git 工作树。World 夹具安装测试用渲染组合，模拟完成进度。资源使用 FakeResourceGateway。天空用真实 Scene、Bridge、Extractor 与 ProofGateway，模拟提交和呈现。CPU 时序缺口可复现，不据此推断驱动故障。R11 到等待判定为实测，之后样例是否退出依代码分支推导。R12 仅在临时副本计数。
- **配置和结构**　R10 编译实际请求配置语句及解析头并调用真实报告检查器。R16 执行脚本策略片段与子进程。R17 复用真实注册条件和标签过滤，模拟硬件谓词。R13 复算带原始帧哈希的历史工件，R18 是文本结构计数。没有用模型估算值代替运行结果。
- **等级与成本**　P0 正确性或严重资源风险，P1 性能或演进，P2 维护、易用性与验证覆盖，P3 可选改进。低成本约束在局部行为和测试，中成本涉及多个调用者或状态迁移，高成本涉及多代并存、后端验证或受控性能比较。成本是设计估计，未测工期。

## 对抗复核记录

按送审命题计数。根因相同的现象合并，重复核查不增加问题数。没有完成独立运行的探索不计入已验证清单。

|独立方向|保留与反驳|剔除或降级|
|---|---|---|
|场景与提取|R01、R06、R12。整缓冲拒绝不能反驳回执错误，晚登记能解除天空问题。|3 项保留，0 项删除。撤回“所有替换都卡住”的范围推论。|
|资源|R03、R04、R14。按 CPU 卸载准入前后拆分。覆盖同步/异步、延迟终态与取消非末位对照。|3 项保留，0 项删除。R14 无立即成功承诺，降至 P2。|
|Engine|R05、R07、R11。串行退出、普通 false 和连续帧均有正对照。|3 项保留，0 项删除。排除“Render 未 ready 就消耗帧号”。|
|功能接入|R02 由主审补跑 4 个组合。粒子存在 CPU billboard 和 metadata-only 两条分支。|剔除 1 个笼统判断，即粒子完全未接入。|
|核心任务与事件|独立专项未完成最终总结，主审提取可读的最小源码重跑 R09、R15。|两组进入清单。HAL 通道统一和外部依赖图拒绝两项缺少清晰的调用契约，未独立立项。其他未复验探索不作结论。|
|平台工程|R10、R16、R17。显式开关、低画质请求和 DX12 关闭都有对照。|剔除 3 项，分别为环境永久丢失、Shipping 的 Direct 也写错、D3D12MA shared 目标与 DLL 规则错误。最后一项仅在配置级核过。|
|渲染|R13 由主审复算，R18 由包含图与 Git 热点支持。|两项不成立的推断为“主路径默认并行录制”和“已有反射 Hi-Z 即已启用对象遮挡”。GPU 调度优化只列条件。|
|独立反驳|复核 R03–R05 的共享、迟到事件和未发布实体。R08 由主审析构探针确认。|排除 1 项，把创建回执误写扩展为跨 Scene 呈现签领。`EcsSceneRenderProofGateway.cpp:952–1077` 和 `Tests/EcsSceneRenderProofGatewayValidation/main.cpp:1309` 有独立来源校验。|

下列路径均相对仓库根，行号锁定 [本次工作树](README.md)。每项配套的替代方案、性能/内存/编译、迁移和验收详见同编号的 [方案比较](Recommendations.md)。

<a id="r01"></a>
## R01　跨场景创建回执写入同号实体

**P0　·　成本低　·　已复现**　Scene / ECS　[方案和验收](Recommendations.md#r01) · [交互卡片](ArchitectureReport.html#R01)

SceneCommandBuffer::Add(receipt) 只取出 EntityHandle。提交时检查缓冲区归属，没有检查创建回执来自哪个 Scene。槽位和 generation 可在不同 Scene 重合。

新建 A、B 的首实体都是 (0,0)。B 拒绝来自 A 的整份缓冲，却能用自己的缓冲消费 A 已解析的回执。B 得到原本不属于它的片段，编辑预览、多 World 或异步生成会扩大误写面。

**实测或可重算记录**　foreign_buffer_rejected=1 · foreign_receipt_applied=1 · A_foreign_fragment=0 · B_foreign_fragment=1 · B_value=7

**期望与反例**　外来回执返回 InvalidTarget，B 不产生写入。同一 Scene 的合法延后引用仍可用。录制时尚未解析允许先 Create 后 Add，执行 Add 时仍未解析才会被拒绝。

```powershell
py -3 -B "$p/audit.py" scene
```

**源码摘录**　[`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1464–1470`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1464)

```text
 1464  return Record([state, value](SceneEcsRuntime& runtime, ECS::CommandError& error)
 1465  {
 1466      const std::optional<ECS::EntityHandle> resolvedEntity = state->GetEntity();
 1467      if (!resolvedEntity.has_value() ||
 1468          !runtime.AddFragment<T>(*resolvedEntity, value))
 1469      {
 1470          error = ECS::CommandError::InvalidTarget;
```

**关联路径**

- [`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1464–1470`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1464)
- [`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:204–224`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L204)
- [`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1350–1374`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1350)
- [`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1593–1611`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1593)
- [`Source/Runtime/ECS/Private/Commands.cpp:260–271`](../Source/Runtime/ECS/Private/Commands.cpp#L260)

**建议**　回执状态保存不可变 SceneRuntimeId。所有消费回执的重载在录制时只检查不可变来源，回放时再验证来源、解析状态和代际，沿用现有拒绝结果。跨缓冲的同 Scene 语义保留。

<a id="r02"></a>
## R02　销毁需要的确认无人负责

**P0　·　成本中　·　已复现**　Scene / World / Engine / Audio / Scripting　[方案和验收](Recommendations.md#r02) · [交互卡片](ArchitectureReport.html#R02)

Scene 的单项、批量和命令默认要求 All。按片段推断又会额外加入 Audio 或 Script。World 组合可没有这些桥。命令已 Applied 只要求进入销毁流程，无法说明确认集合可满足。

默认 World 组合夹具中，无附加要求的空实体两次排空。加入 AudioEmitter 或 ScriptBehaviour 会停在 CleanupRequired。普通实体走命令默认参数也停住。压力样例 churn 走这条入口，原用例手工 Ack(All)。未实跑完整压力场景。

**实测或可重算记录**　空实体 2 次 drained=1。32 次后 Audio 4/0、Script 64/0、默认命令 511/3（要求位/已确认位），各余 1 实体。夹具补确认后均 drained_after=1。

**期望与反例**　可接入的实体最终回收，缺消费者的片段在接纳时给出诊断。测试补位只用于隔离原因，产品不得代签资源或呈现证据。

```powershell
py -3 -B "$p/audit.py" cleanup
```

**源码摘录**　[`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1383–1390`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1383)

```text
 1383  [[nodiscard]] SceneCommandReceipt RequestDestroy(
 1384      ECS::EntityHandle entity,
 1385      CleanupDomainMask requiredCleanupDomains = ToCleanupDomainMask(CleanupDomain::All))
 1386  {
 1387      return Record([entity, requiredCleanupDomains](SceneEcsRuntime& runtime,
 1388                                                      ECS::CommandError& error)
 1389      {
 1390          if (runtime.RequestDestroy(entity, requiredCleanupDomains) != DestroyRequestResult::Accepted)
```

**关联路径**

- [`Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h:1383–1390`](../Source/Runtime/Scene/Include/Scene/ECS/SceneEcsRuntime.h#L1383)
- [`Source/Runtime/Scene/Include/Scene/ECS/Fragments.h:84–100`](../Source/Runtime/Scene/Include/Scene/ECS/Fragments.h#L84)
- [`Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp:79–137`](../Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp#L79)
- [`Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp:2285–2356`](../Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp#L2285)
- [`Source/Runtime/Engine/Private/Engine.cpp:578–595`](../Source/Runtime/Engine/Private/Engine.cpp#L578)
- [`Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp:199–207`](../Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp#L199)
- [`Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp:878–922`](../Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp#L878)
- [`Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp:4068–4081`](../Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp#L4068)
- [`Tests/RenderingStressSampleValidation/main.cpp:2055–2075`](../Tests/RenderingStressSampleValidation/main.cpp#L2055)

**建议**　把自动推断与显式全域要求分开。由每个 World 在接纳片段及申请销毁时验证已注册的确认方，普通 churn 先迁到推断路径。不能证明没有外部状态的域要拒绝或保留并诊断。

<a id="r03"></a>
## R03　同键重获使旧闭包回执失去终态

**P0　·　成本中　·　已复现**　ResourceRuntime / ResourceSceneAdapters / Engine　[方案和验收](Recommendations.md#r03) · [交互卡片](ArchitectureReport.html#R03)

ReactivatePublishedRoot 清除待释放代际并调用 CancelExactUnload。旧 pending 随后被跳过，只有精确命中的退役准入才把 Queued 转到下一阶段。所有权重新激活，没有同时结算之前已受理的请求。

最后一个租约已交给 BeginSceneAssetClosureRelease，在 owner 下一次泵送前同步或异步命中同一缓存。新租约有效，新一代最终可完成，旧 coordinator 仍无法确认，正常退出要求清空的回执也会留下。

**实测或可重算记录**　sync / async · oldGen=1 newLease=1 queued=1 terminal=0 NotTerminalAck=1 releases=0 · newGen=2 oldQueued=1 newCompleted=1

**期望与反例**　更新线程应能确认旧代已被接替且仍共享，新租约保持有效，不产生虚假的 GPU Released。无重获和普通共享释放保留原时序。

```powershell
py -3 -B "$p/audit.py" res
```

**源码摘录**　[`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:2408–2414`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L2408)

```text
 2408  found->second.ownership = RootOwnershipState::Active;
 2409  found->second.pendingClosureGeneration = 0;
 2410  if (m_assetResidencyControl)
 2411  {
 2412      m_assetResidencyControl->CancelExactUnload(assetKey);
 2413  }
 2414  return true;
```

**关联路径**

- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:2408–2414`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L2408)
- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:218–234`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L218)
- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:2306–2339`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L2306)
- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:2850–2861`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L2850)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:813–839`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L813)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:1043–1057`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L1043)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp:940–979`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp#L940)

**建议**　在 manager 的同一临界区记下精确 root、closureGeneration 和接替原因。由更新线程消费一次。只有满足现有共享完成语义才复用 CompletedShared，否则显式区分接替。锁内不调用外部回调。

<a id="r04"></a>
## R04　旧 GPU 代退役时新建请求丢失

**P0　·　成本高　·　已复现**　ResourceRuntime / Render / ResourceSceneAdapters　[方案和验收](Recommendations.md#r04) · [交互卡片](ArchitectureReport.html#R04)

QueueRenderResourceTree 以 AssetId 查到旧映射便跳过非 Replace 的 Create。CPU 已能发布新对象时，旧 GPU 句柄还在退役。旧代终态清掉映射后，缓存命中不再发 Ready。

旧纹理 GPUReady 后触发卸载，延迟 Released，在此窗口加载同键。CPU 新对象入缓存，资源解析仍暴露旧代。模型或环境若读到旧终态还可能提前放弃新实例。

**实测或可重算记录**　new CPU object=1 · new Ready events=1 · old handle visible=1 · after Released + 32 ticks + cache hit: NotFound=1 reserves=1 uploads=1

**期望与反例**　新的有效 CPU 发布最终应对应一次有效上传，旧代完成只能删除旧映射。手工 PublishRenderResource 能恢复，先 Released 后重载也正常。实际驱动时长未测。

```powershell
py -3 -B "$p/audit.py" res
```

**源码摘录**　[`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:1534–1545`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L1534)

```text
 1534  const AssetId assetId{resource.GetId()};
 1535  const auto tracked = m_trackedResources.find(assetId);
 1536  if (tracked != m_trackedResources.end())
 1537  {
 1538      if (tracked->second.kind != kind)
 1539      {
 1540          ++m_renderStats.gatewayRejections;
 1541          continue;
 1542      }
 1543      if (resourceOperation !=
 1544          RenderResourceContentOperation::Replace)
 1545          continue;
```

**关联路径**

- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:1534–1545`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L1534)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:241–255`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L241)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:274–299`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L274)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:897–916`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L897)
- [`Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp:1430–1457`](../Source/Runtime/ResourceRuntime/Private/ResourceSubsystem.cpp#L1430)
- [`Source/Runtime/Render/Private/Runtime/RenderResourceReservationDirectory.cpp:214–258`](../Source/Runtime/Render/Private/Runtime/RenderResourceReservationDirectory.cpp#L214)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp:680–687`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp#L680)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsEnvironmentLoadCoordinator.cpp:328–336`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsEnvironmentLoadCoordinator.cpp#L328)

**建议**　在 ResourceSubsystem 记录最新 CPU 发布身份和待建意图。退役期间新消费者观察可等待状态。精确旧句柄终态时复核最新 CPU 身份和需求，再发一次 Create。迟到的卸载也按代际取消。

<a id="r05"></a>
## R05　连续销毁让先请求的 World 等不到排空

**P0　·　成本中　·　已复现**　Engine / World　[方案和验收](Recommendations.md#r05) · [交互卡片](ArchitectureReport.html#R05)

DestroyWorld 把 m_activeWorld 当作唯一退役调度位置。第二个请求覆盖第一个。FinalizeDestroyRequestedWorlds 只处理 active，结束后又优先恢复 live World。

A 活跃，连续请求 B、C 销毁，中间不 Tick。128 次推进后 C 消失、A 已恢复，B 保留且同名创建被拒。普通运行有活性问题。再次请求 B 能解除，不能据此宣称进程永久泄漏。

**实测或可重算记录**　consecutive=1 active=A B=1 C=0 Bstill=1 BcanRecreate=0 accepted=67→131 · repeat B retained=0 · 串行对照 B=0 C=0

**期望与反例**　所有已接纳请求在依赖满足后都能自行完成，保留原活动者，重复请求幂等。使用真实 Engine 和测试 transport，未覆盖原生窗口。

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File "$p/run.ps1" -Probe runtime
```

**源码摘录**　[`Source/Runtime/Engine/Private/Engine.cpp:670–674`](../Source/Runtime/Engine/Private/Engine.cpp#L670)

```text
  670
  671      // Destruction is asynchronous: Tick keeps this World active until the
  672      // global ECS owner publishes and observes its exact removal proof.
  673      m_activeWorld = found->second.world.get();
  674  }
```

**关联路径**

- [`Source/Runtime/Engine/Private/Engine.cpp:670–674`](../Source/Runtime/Engine/Private/Engine.cpp#L670)
- [`Source/Runtime/Engine/Private/Engine.cpp:778–819`](../Source/Runtime/Engine/Private/Engine.cpp#L778)
- [`Source/Runtime/Engine/Private/Engine.cpp:861–889`](../Source/Runtime/Engine/Private/Engine.cpp#L861)
- [`Source/Runtime/Engine/Private/Engine.cpp:555–565`](../Source/Runtime/Engine/Private/Engine.cpp#L555)
- [`Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp:805–822`](../Source/Runtime/Engine/Private/ECS/WorldEcsRuntimeComposition.cpp#L805)
- [`Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp:1119–1122`](../Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp#L1119)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp:818–830`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp#L818)

**建议**　把请求与开始排空分开，保留正在排空的 World。每次结束先从现有有序表选待处理者，队列耗尽才恢复仍存活的原活动者。已接纳资源但尚未首发的 World 要另测。静态反例是 BeginShutdown 同步取消，未知 Scene 可能被拒并保留为 FailedRetained。应先验证退役可受理，保留有据可查的失败或重试路径，不能假设换序会自动恢复。

<a id="r06"></a>
## R06　天空盒直接替换漏掉已登记的退役证明

**P0　·　成本中　·　已复现**　RenderExtraction / Engine / Scene / ResourceSceneAdapters　[方案和验收](Recommendations.md#r06) · [交互卡片](ArchitectureReport.html#R06)

单个 sky 槽按内容判变。A 换成 B 产生 Upsert 或同值无变更。待处理屏障需要精确 Remove 或全量重置。旧身份消失这一事实没有送到先登记的屏障。

A 已保留且先申请退役，随后 A→B→空。真实 Scene、提取器、证明网关接收模拟的严格递增呈现进度。B 已获证明，A 还在等待。不能推广到先切换再申请或所有环境切换。

**实测或可重算记录**　early=1 A_pending=1 A_presented=0 B_presented=1 · early=0 A_pending=0 A_presented=1 B_presented=1 · full reset 后 701@5/10

**期望与反例**　旧身份确实退出且替换被可靠接收后，要关联到实际呈现的帧。晚申请有历史证据可用，后续 full reset 也能恢复。同内容换身份同样需要处理。

```powershell
py -3 -B "$p/audit.py" scene gateway
```

**源码摘录**　[`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:1615–1621`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L1615)

```text
 1615  if (sceneUpdate.sky.has_value() &&
 1616      sceneUpdate.sky->operation == RenderSceneMutationOperation::Remove &&
 1617      m_acceptedScene.has_value() && m_acceptedScene->skySourceId != 0)
 1618  {
 1619      addExplicitRemoval(EcsRenderSceneRetainedMemberType::Skybox,
 1620                         m_acceptedScene->skySourceId);
 1621  }
```

**关联路径**

- [`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:1615–1621`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L1615)
- [`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:1204–1205`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L1204)
- [`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:1547–1559`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L1547)
- [`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:1894–1924`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L1894)
- [`Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp:600–617`](../Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp#L600)
- [`Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp:908–912`](../Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp#L908)
- [`Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp:1210–1277`](../Source/Runtime/Engine/Private/ECS/EcsSceneRenderProofGateway.cpp#L1210)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsEnvironmentLoadCoordinator.cpp:463–489`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsEnvironmentLoadCoordinator.cpp#L463)

**建议**　当已接受的 skySourceId 变化时，让替换对应一次可追溯的场景变更，并把旧身份记入移除证据。仅提交候选被接受后更新基线，若旧身份回归则撤销旧证明。

<a id="r07"></a>
## R07　初始化抛异常绕过作业池回滚

**P0　·　成本中　·　已复现**　Engine / Core / Render　[方案和验收](Recommendations.md#r07) · [交互卡片](ArchitectureReport.html#R07)

Engine::Initialize 先启动 JobSystem，接着按 InitializeSubsystems 的布尔返回回滚。组合构造器对非法渲染设置抛异常，尚未来得及建立 initialized 或 rollbackPending 标志。

冷启动、完整依赖、1 个 worker、renderScale=0。异常发生在窗口及 GPU 初始化之前。Shutdown 和析构没有停止本次启动的池。宿主重试可能继承已有线程。样例禁用自动启池，不能据此断言每次样例启动均受影响。

**实测或可重算记录**　invalid_argument · initialized=0 diag=0 · after explicit Shutdown jobs=1 workers=1 · after destructor jobs=1 workers=1 · false 对照 clean=1 jobs=0

**期望与反例**　所有失败出口均有诊断，只有本次真正取得的资源允许回滚。外部预启动池的归属需单独约定，不能在 catch 中无条件关闭全局池。

```powershell
py -3 -B "$p/audit.py" init
```

**源码摘录**　[`Source/Runtime/Engine/Private/Engine.cpp:148–164`](../Source/Runtime/Engine/Private/Engine.cpp#L148)

```text
  148  if (m_config.enableJobSystem)
  149  {
  150      Diagnostics::RecordTraceInstant(
  151          m_config.startupTraceContext,
  152          "Engine.JobSystem.Initialize",
  153          {{"workerCount", std::to_string(m_config.jobWorkerCount)}});
  154      JobSystem::Get().Initialize(m_config.jobWorkerCount);
  155  }
  156
  157  if (!InitializeSubsystems())
  158  {
  159      RVX_CORE_ERROR("=== RenderVerseX Engine Initialization Failed ===");
  160      const bool rollbackComplete = RollbackFailedInitialization();
  161      if (rollbackComplete && m_config.enableJobSystem)
  162      {
  163          JobSystem::Get().Shutdown();
  164      }
```

**关联路径**

- [`Source/Runtime/Engine/Private/Engine.cpp:148–164`](../Source/Runtime/Engine/Private/Engine.cpp#L148)
- [`Source/Runtime/Engine/Private/Engine.cpp:84–89`](../Source/Runtime/Engine/Private/Engine.cpp#L84)
- [`Source/Runtime/Engine/Private/Engine.cpp:371–379`](../Source/Runtime/Engine/Private/Engine.cpp#L371)
- [`Source/Runtime/Engine/Private/Engine.cpp:946–980`](../Source/Runtime/Engine/Private/Engine.cpp#L946)
- [`Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp:177–185`](../Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp#L177)
- [`Source/Runtime/Core/Private/Job/JobSystem.cpp:12–45`](../Source/Runtime/Core/Private/Job/JobSystem.cpp#L12)

**建议**　在 Engine 启动范围内记录已取得的责任，用统一的撤销路径处理 false 和异常。先校验纯值设置。若 Render 排空失败仍保留可重试所有权，原始错误保留。

<a id="r08"></a>
## R08　Ref 重置到同一对象时提前析构

**P0　·　成本低　·　析构探针**　Core / RHI　[方案和验收](Recommendations.md#r08) · [交互卡片](ArchitectureReport.html#R08)

Ref<T>::Reset 先 TryDelete，再保存传入地址并 AddRef。传入 r.Get() 且 r 为唯一持有者时，当前对象在替换之前被析构。接口未标注同址禁令。

两份强引用时正常，降为唯一引用后在 Reset 内进入析构。探针在析构见证点主动停止，没有执行后续访问。仓库搜索未发现明确的 r.Reset(r.Get()) 产品调用，不能声称现有画面或后端发生崩溃。

**实测或可重算记录**　control owners=2 · before owners=1 · destructor during Reset(same) · 见证进程按设计退出 7

**期望与反例**　合法自重置保持对象存活、引用计数不变，最终仅析构一次。热路径的裸指针必须仍由某个活引用保护，跨线程借用不在本修正范围。

```powershell
py -3 -B "$p/audit.py" ref
```

**源码摘录**　[`Source/Runtime/Core/Include/Core/RefCounted.h:146–152`](../Source/Runtime/Core/Include/Core/RefCounted.h#L146)

```text
  146  void Reset(T* ptr = nullptr)
  147  {
  148      TryDelete();
  149      m_ptr = ptr;
  150      if (m_ptr)
  151          m_ptr->AddRef();
  152  }
```

**关联路径**

- [`Source/Runtime/Core/Include/Core/RefCounted.h:146–152`](../Source/Runtime/Core/Include/Core/RefCounted.h#L146)
- [`Source/Runtime/Core/Include/Core/RefCounted.h:24–47`](../Source/Runtime/Core/Include/Core/RefCounted.h#L24)
- [`Source/Runtime/Core/Include/Core/RefCounted.h:104–125`](../Source/Runtime/Core/Include/Core/RefCounted.h#L104)
- [`Source/Runtime/Core/Include/Core/RefCounted.h:163–169`](../Source/Runtime/Core/Include/Core/RefCounted.h#L163)
- [`Source/Runtime/Render/Private/Pipelines/FrameBindingResources.cpp:1107`](../Source/Runtime/Render/Private/Pipelines/FrameBindingResources.cpp#L1107)

**建议**　先取得替代对象的强引用，再转移并释放旧引用。可为同址做快速返回。核对赋值中引用来自旧对象内部成员的情况，优先复用已有 move 逻辑。

<a id="r09"></a>
## R09　任务失败被吞掉或使图停在未完成

**P0　·　成本中　·　已复现**　Core / Animation / Particle　[方案和验收](Recommendations.md#r09) · [交互卡片](ArchitectureReport.html#R09)

ParallelFor 的 worker 路径只调用 future.wait()。JobGraph 提交后不消费返回的结果，节点抛出会跳过 OnJobComplete。二者都把等待和成功混在一起。

编号 0 的工作抛出。内联调用者收到异常，1 worker 时正常返回但首批未完成。另一个节点图在池已清空后仍未完成。动画与 CPU 粒子实际调用 ParallelFor，未证实它们自然抛出，图的生产热路径未确认。

**实测或可重算记录**　workers=0 caught=1 progress=0000 · workers=1 caught=0 progress=0011 · graph complete=0 completed=0 successor=0 · Reset 后 completed=2

**期望与反例**　批处理返回前所有借用都已结束。错误可观察且不因线程数变化而丢失。图要能进入失败终态，不把失败节点的后继当成功执行。

```powershell
py -3 -B "$p/audit.py" core
```

**源码摘录**　[`Source/Runtime/Core/Private/Job/JobGraph.cpp:148–154`](../Source/Runtime/Core/Private/Job/JobGraph.cpp#L148)

```text
  148  for (JobNode* job : readyJobs)
  149  {
  150      JobSystem::Get().Submit([this, job]() {
  151          job->Execute();
  152          OnJobComplete(job);
  153      });
  154  }
```

**关联路径**

- [`Source/Runtime/Core/Private/Job/JobGraph.cpp:148–154`](../Source/Runtime/Core/Private/Job/JobGraph.cpp#L148)
- [`Source/Runtime/Core/Private/Job/JobGraph.cpp:157–185`](../Source/Runtime/Core/Private/Job/JobGraph.cpp#L157)
- [`Source/Runtime/Core/Include/Core/Job/JobSystem.h:318–355`](../Source/Runtime/Core/Include/Core/Job/JobSystem.h#L318)
- [`Source/Runtime/Animation/Private/Runtime/AnimationEvaluator.cpp:49–56`](../Source/Runtime/Animation/Private/Runtime/AnimationEvaluator.cpp#L49)
- [`Source/Runtime/Particle/Private/GPU/CPUParticleSimulator.cpp:696–702`](../Source/Runtime/Particle/Private/GPU/CPUParticleSimulator.cpp#L696)

**建议**　批次全数 join，按批次顺序保留首个异常再传播。图节点捕获失败，取消依赖分支，等待在途节点后统一通知。对提交本身抛错也要排空已提交任务。

<a id="r10"></a>
## R10　Shipping 报告的 Low 与解析出的 Medium 不一致

**P0　·　成本中　·　配置探针**　Tests / Engine / RenderContracts / Render　[方案和验收](Recommendations.md#r10) · [交互卡片](ArchitectureReport.html#R10)

Consumer 把 Low 写死在报告里。初始化只调整 GPU 路径、阴影和光追，质量请求沿用 Medium。检查器要求报告为 Low，却没有与同一帧的有效质量做交叉核对。

直接抽取 Consumer 的设置语句编译公共头文件，解析出 medium。真实 Python 检查器使用隔离夹具会接受写死的 Low，拒绝 Medium。此结果证明配置与声明不符，没有测量实际 GPU 帧画质。

**实测或可重算记录**　consumer writer=Low, observed=medium, explicit_low_control=low · checker Low accepted · Medium rejected

**期望与反例**　若产品门槛要求 Low，实际请求、解析结果、已执行帧和报告须一致。Direct 已被显式选择，不归入此问题。

```powershell
py -3 -B "$p/audit.py" quality
```

**源码摘录**　[`Tests/ShippingConsumer/main.cpp:351–355`](../Tests/ShippingConsumer/main.cpp#L351)

```text
  351  << "  \"width\": " << options.width << ",\n"
  352  << "  \"height\": " << options.height << ",\n"
  353  << "  \"quality\": \"Low\",\n"
  354  << "  \"renderPath\": \"Direct\",\n"
  355  << "  \"requestedBackend\": \""
```

**关联路径**

- [`Tests/ShippingConsumer/main.cpp:351–355`](../Tests/ShippingConsumer/main.cpp#L351)
- [`Tests/ShippingConsumer/main.cpp:468–471`](../Tests/ShippingConsumer/main.cpp#L468)
- [`Source/Runtime/RenderContracts/Include/RenderContracts/RenderPipelineProfile.h:165`](../Source/Runtime/RenderContracts/Include/RenderContracts/RenderPipelineProfile.h#L165)
- [`Source/Runtime/RenderContracts/Include/RenderContracts/RenderPipelineProfile.h:258–270`](../Source/Runtime/RenderContracts/Include/RenderContracts/RenderPipelineProfile.h#L258)
- [`Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp:304–307`](../Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp#L304)
- [`Scripts/check_shipping_evidence.py:317`](../Scripts/check_shipping_evidence.py#L317)

**建议**　显式选择 Low，并从实际完成帧的有效质量生成证据。缺证据、回退或身份不匹配时失败，保留检查器的目标值。

<a id="r11"></a>
## R11　加载等待绑定到了未发布的序号

**P1　·　成本中　·　受控链路**　Samples / Engine / RenderExtraction　[方案和验收](Recommendations.md#r11) · [交互卡片](ArchitectureReport.html#R11)

SampleRunner 在有限帧模式下假设没前进就等 published+1。Render 未就绪会提前返回，但进入提取后才遇到 RequiredAssetUnresolved 时尝试号已经消耗。加载逻辑允许继续推进。

第 1 帧成功，第 2 次提取失败，第 3 帧可呈现。真实等待判定为 TargetPresentationSuperseded。源码的加载重试只针对跳过或表面暂停，后续有退出分支。探针没有驱动整个 GUI 到退出。

**实测或可重算记录**　before=1 after=1 outerAttempt=2 guessed=2 presented=3 outcome=7 rejects=1 · 连续对照 guessed=2 presented=2 outcome=0

**期望与反例**　加载阶段没承诺的序号不应成为精确目标。已接收的捕获帧仍然必须精确对应，不能容忍错帧。

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File "$p/run.ps1" -Probe runtime
```

**源码摘录**　[`Samples/Common/Private/SampleRunner.cpp:5911–5918`](../Samples/Common/Private/SampleRunner.cpp#L5911)

```text
 5911  if (publishedAfterOuterTick > publishedBeforeOuterTick)
 5912  {
 5913      return publishedAfterOuterTick;
 5914  }
 5915  return publishedBeforeOuterTick ==
 5916                 std::numeric_limits<uint64>::max()
 5917             ? publishedBeforeOuterTick
 5918             : publishedBeforeOuterTick + 1u;
```

**关联路径**

- [`Samples/Common/Private/SampleRunner.cpp:5911–5918`](../Samples/Common/Private/SampleRunner.cpp#L5911)
- [`Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp:277–290`](../Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp#L277)
- [`Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp:312–338`](../Source/Runtime/Engine/Private/ECS/EcsRenderRuntimeComposition.cpp#L312)
- [`Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp:976–980`](../Source/Runtime/RenderExtraction/Private/ECS/EcsFrameExtractor.cpp#L976)
- [`Samples/Common/Private/RuntimeFrameDriver.cpp:299–307`](../Samples/Common/Private/RuntimeFrameDriver.cpp#L299)
- [`Samples/Common/Private/SampleRunner.cpp:8736–8750`](../Samples/Common/Private/SampleRunner.cpp#L8736)
- [`Samples/Common/Private/SampleRunner.cpp:8875–8890`](../Samples/Common/Private/SampleRunner.cpp#L8875)
- [`Samples/Common/Private/SampleRunner.cpp:9501–9518`](../Samples/Common/Private/SampleRunner.cpp#L9501)

**建议**　仅在非捕获、非确定性加载窗口先等实际新发布，再锁定首次接收的序号并核对呈现。沿用原截止时间和帧数预算。

<a id="r12"></a>
## R12　批量生成按回执逐次扫描

**P1　·　成本中　·　插桩计数**　ECS / Scene / Samples　[方案和验收](Recommendations.md#r12) · [交互卡片](ArchitectureReport.html#R12)

EntityCommandBuffer::CommitTransaction 为保证原子性在成功前隐藏新句柄。ResolveTarget 在 pending 里按回执状态逐条 find_if。第 i 个新实体每次 Add 要比较 i 个状态。

令 N 个实体各有 k 次引用，探针计数符合 k·N·(N+1)/2。SceneSpawnTransaction 默认 k=8。初次加载或单次大批 churn 有规模风险，和稳定帧查询耗时需分开。

**实测或可重算记录**　N=512 / 1024 / 2048 · k=1 比较 131328 / 524800 / 2098176 · k=8 比较 1050624 / 4198400 / 16785408

**期望与反例**　成功与失败事务保留相同可见性和结果顺序，目标解析随操作数线性增长。计数在临时 Commands.cpp 副本加入，不用一次插桩时长预测 FPS。

```powershell
py -3 -B "$p/audit.py" transaction
```

**源码摘录**　[`Source/Runtime/ECS/Private/Commands.cpp:390–400`](../Source/Runtime/ECS/Private/Commands.cpp#L390)

```text
  390
  391  if (target.receipt->entity.has_value())
  392  {
  393      return *target.receipt->entity;
  394  }
  395
  396  const auto found = std::find_if(pending.begin(), pending.end(), [&target](const PendingReceipt& candidate)
  397  {
  398      return candidate.state == target.receipt;
  399  });
  400  return found != pending.end() ? found->entity : EntityHandle::Invalid();
```

**关联路径**

- [`Source/Runtime/ECS/Private/Commands.cpp:390–400`](../Source/Runtime/ECS/Private/Commands.cpp#L390)
- [`Source/Runtime/ECS/Private/Commands.cpp:325–348`](../Source/Runtime/ECS/Private/Commands.cpp#L325)
- [`Source/Runtime/ECS/Private/Commands.cpp:363–373`](../Source/Runtime/ECS/Private/Commands.cpp#L363)
- [`Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp:1586–1627`](../Source/Runtime/Scene/Private/ECS/SceneEcsRuntime.cpp#L1586)
- [`Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp:3925–3943`](../Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp#L3925)
- [`Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp:4690–4723`](../Samples/RenderVerseSamples/Scenes/RenderingStressSample.cpp#L4690)

**建议**　以当前事务创建顺序给未决回执一个稠密索引。按下标取出后验证所属事务和状态身份，保留已解析句柄路径及最后统一公开。

<a id="r13"></a>
## R13　Bistro 漫游合并达标掩盖单轮长尾

**P1　·　成本高　·　历史实测**　Render / Samples / Engine　[方案和验收](Recommendations.md#r13) · [交互卡片](ArchitectureReport.html#R13)

同一历史可执行文件的提前准备能覆盖部分等待，但没有消除单帧构图、录制和移动视图处理。混合分位数掩盖分轮波动。原始报告已判失败，具体 CPU 根因尚未隔离。

7C3BA266AB6A 的提前准备组平均 68.54 FPS。最慢 60 个间隔对应 graphBuild 均值 5.395 ms、graphRecord 5.311 ms，全组为 4.332、4.717。存在相关性，排队、时钟与系统负载仍可能解释部分差异。

**实测或可重算记录**　tourcpu-g-tour-bench · P95 15.7829 / 15.8623 / 17.5846 / 15.8338 ms · 合并 16.1806 · 36/1200 超过 16.67 ms

**期望与反例**　4 轮每轮平均至少 60 FPS 且 P95 ≤ 16.67 ms。先用当前源码同机同路线重建基线，再判断是否值得换实现。

```powershell
py -3 -B "$p/perf.py"
```

**源码摘录**　[`Samples/Common/Private/SampleRunner.cpp:8817–8826`](../Samples/Common/Private/SampleRunner.cpp#L8817)

```text
 8817  const bool prepareNext = prepareTourAhead && deterministicEpochActive &&
 8818      deterministicTick >= 4 && (benchmarkSeriesEnabled
 8819          ? deterministicTick < finalTick : deterministicTick + 1 < finalTick) &&
 8820      !captureFrame && !captureQueued && sampleReady;
 8821  RuntimeFrameWaitResult waitResult;
 8822  if (prepareNext)
 8823  {
 8824      presentedEngine = engine.GetRenderRuntimeDiagnostics();
 8825      if (!presentedEngine->available ||
 8826          presentedEngine->requiredSceneFrameSequence != targetSequence)
```

**关联路径**

- [`Samples/Common/Private/SampleRunner.cpp:8817–8826`](../Samples/Common/Private/SampleRunner.cpp#L8817)
- [`Samples/Common/Private/SampleRunner.cpp:8841–8862`](../Samples/Common/Private/SampleRunner.cpp#L8841)
- [`Source/Runtime/Render/Private/Renderer/SceneDrawPreparation.cpp:600–644`](../Source/Runtime/Render/Private/Renderer/SceneDrawPreparation.cpp#L600)
- [`Source/Runtime/Render/Private/Renderer/SceneDrawPreparation.cpp:1148–1172`](../Source/Runtime/Render/Private/Renderer/SceneDrawPreparation.cpp#L1148)
- [`Source/Runtime/Render/Private/Graph/RenderGraph.cpp:1020–1026`](../Source/Runtime/Render/Private/Graph/RenderGraph.cpp#L1020)
- [`Source/Runtime/Render/Private/Renderer/SceneRenderer.cpp:5875–5885`](../Source/Runtime/Render/Private/Renderer/SceneRenderer.cpp#L5875)
- [`Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md:86–94`](../Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md#L86)

**建议**　先分离每阶段的工作量和等待。若实际构图成本集中在重复描述生成，复用不可变布局或容量，逐帧重绑 access、身份及结果。若热点不在这里立即停止该方向。

<a id="r14"></a>
## R14　末位订阅取消后同键立即重试没有句柄

**P2　·　成本中　·　已复现**　ResourceRuntime / ResourceSceneAdapters　[方案和验收](Recommendations.md#r14) · [交互卡片](ArchitectureReport.html#R14)

RequestPreparedLoad 优先合并到 in-flight 表。最后一名订阅者取消后，该 operation 已拒绝新订阅，泵送前仍可被命中。新增订阅与选择操作不在同一个可成功的步骤。

同一帧取消再申请，内联和两个 worker 都拿到空句柄。调用方若把无效句柄当加载失败就失去一次机会。接口没有承诺立即重试必成，按可恢复性与可诊断性排序。

**实测或可重算记录**　workers=0 / 2 · partial same ID=1 · last immediate handle=0 · post-pump request=1 Ready=1

**期望与反例**　非最后一次取消保持合并。最后取消后应接纳新请求，或返回能区分取消清理中的明确结果。旧结果不得污染新发布。

```powershell
py -3 -B "$p/audit.py" cancel
```

**源码摘录**　[`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:3414–3418`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L3414)

```text
 3414  const auto inFlight = m_inFlightLoads.find(assetKey);
 3415  if (inFlight != m_inFlightLoads.end())
 3416  {
 3417      return inFlight->second;
 3418  }
```

**关联路径**

- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:3414–3418`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L3414)
- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:3653–3660`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L3653)
- [`Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp:4448–4455`](../Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp#L4448)
- [`Source/Runtime/ResourceRuntime/Private/ResourceLoadOperation.cpp:147–176`](../Source/Runtime/ResourceRuntime/Private/ResourceLoadOperation.cpp#L147)
- [`Source/Runtime/ResourceRuntime/Include/Resource/ResourceManager.h:851–859`](../Source/Runtime/ResourceRuntime/Include/Resource/ResourceManager.h#L851)
- [`Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp:154–161`](../Source/Runtime/ResourceSceneAdapters/Private/ECS/EcsSceneAssetLoadCoordinator.cpp#L154)

**建议**　在查表准入过程中尝试取得真实订阅，确认已不可订阅则绑定新的 requestId。旧操作按原 ID 排空，不能只在锁外预检一次取消标志。

<a id="r15"></a>
## R15　事件从通道转入类型列表时继续传播

**P2　·　成本中　·　已复现**　Core / HAL / RuntimeServices　[方案和验收](Recommendations.md#r15) · [交互卡片](ArchitectureReport.html#R15)

EventBus::Publish 分别处理通道和类型订阅。各自排序。通道消费者将 handled 置真后，第一个类型回调仍会先执行一次才检查。公开说明写着按优先级并在 handled 后停止。

同列表高优先级消费能正确阻止后续回调。跨列表却出现重复消费。未找到产品对该组合的强依赖，按公共接口质量排在主链之后。

**实测或可重算记录**　高优先级通道已处理，实得 CT，预期 C。低优先级通道和高优先级类型实得 CT，按全局优先级预期 TC。单列表对照 H。

**期望与反例**　消费后不再调用任何后续处理者。跨通道和类型的优先级作用域应明确。HAL 窗口类型使用 Default 的事实单独审视，不强行改通道。

```powershell
py -3 -B "$p/audit.py" core
```

**源码摘录**　[`Source/Runtime/Core/Include/Core/Event/EventBus.h:235–249`](../Source/Runtime/Core/Include/Core/Event/EventBus.h#L235)

```text
  235
  236  // Also notify channel subscribers
  237  NotifyChannelSubscribers(event.GetChannel(), event);
  238
  239  // Dispatch to type-specific subscribers
  240  for (auto& subscriber : subscribersCopy)
  241  {
  242      // Apply filter
  243      if (!subscriber.filter.Accepts(event))
  244          continue;
  245
  246      subscriber.callback(event);
  247      if (event.handled)
  248          break;
  249  }
```

**关联路径**

- [`Source/Runtime/Core/Include/Core/Event/EventBus.h:235–249`](../Source/Runtime/Core/Include/Core/Event/EventBus.h#L235)
- [`Source/Runtime/Core/Include/Core/Event/EventBus.h:215–216`](../Source/Runtime/Core/Include/Core/Event/EventBus.h#L215)
- [`Source/Runtime/Core/Private/Event/EventBus.cpp:79–121`](../Source/Runtime/Core/Private/Event/EventBus.cpp#L79)
- [`Source/Runtime/Core/Include/Core/Event/Event.h:112–115`](../Source/Runtime/Core/Include/Core/Event/Event.h#L112)
- [`Source/Runtime/Core/Include/Core/Event/Event.h:214–232`](../Source/Runtime/Core/Include/Core/Event/Event.h#L214)

**建议**　先统一消费短路，再将已排序快照按优先级稳定归并，规定同权次序和 All 去重。保持回调在锁外，订阅变更在下一轮可见。

<a id="r16"></a>
## R16　软件适配器许可未传给 Build Truth 子进程

**P2　·　成本低　·　脚本探针**　Tests / RHI_Vulkan / RHI_DX12　[方案和验收](Recommendations.md#r16) · [交互卡片](ArchitectureReport.html#R16)

CI 调用只在父环境设 RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER。脚本根据显式 AllowSoftwareAdapter 开关设置或清除测试环境，证据也取自开关。两端对配置来源的理解不同。

Windows 子 PowerShell 执行真实脚本片段验证继承和还原。仅有 CPU Vulkan 适配器的 Linux 工作流有选择失败风险，未实跑 Linux。Windows 有硬件时未必失败。

**实测或可重算记录**　initial=1 switch=False child=UNSET restored=1 receiptArgument=False · switch=True child=1 restored=1 receiptArgument=True

**期望与反例**　确实获准使用软件设备的 lane，子进程和报告应一致为允许。只准硬件的 lane 和外部环境污染不能被放宽。

```powershell
py -3 -B "$p/audit.py" adapter
```

**源码摘录**　[`Scripts/run_build_truth.ps1:501–511`](../Scripts/run_build_truth.ps1#L501)

```text
  501  $previousSoftwareAdapterAllowed = $env:RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER
  502  $env:RVX_VALIDATION_SOURCE_COMMIT = $sourceCommit
  503  $env:RVX_VALIDATION_PRESET = $testPreset
  504  if ($AllowSoftwareAdapter)
  505  {
  506      $env:RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER = "1"
  507  }
  508  else
  509  {
  510      Remove-Item Env:RVX_NATIVE_ALLOW_SOFTWARE_ADAPTER -ErrorAction SilentlyContinue
  511  }
```

**关联路径**

- [`Scripts/run_build_truth.ps1:501–511`](../Scripts/run_build_truth.ps1#L501)
- [`Scripts/run_build_truth.ps1:563–572`](../Scripts/run_build_truth.ps1#L563)
- [`Scripts/run_build_truth.ps1:609`](../Scripts/run_build_truth.ps1#L609)
- [`.github/workflows/ci.yml:136`](../.github/workflows/ci.yml#L136)
- [`.github/workflows/ci.yml:168–176`](../.github/workflows/ci.yml#L168)
- [`.github/workflows/nightly.yml:231–239`](../.github/workflows/nightly.yml#L231)
- [`Source/Runtime/RHI_Vulkan/Private/VulkanDevice.cpp:484–490`](../Source/Runtime/RHI_Vulkan/Private/VulkanDevice.cpp#L484)
- [`Docs/build-truth.md:20`](../Docs/build-truth.md#L20)

**建议**　在允许软件的 PR/Nightly 调用中显式传开关，文档改为同一用法。验证调用、子进程、报告三者一致。保持默认关闭。

<a id="r17"></a>
## R17　普通 Nightly 会选中仅硬件可跑的 DXR 测试

**P2　·　成本低　·　隔离选择实验**　Tests / RHI_DX12 / ShaderCompiler　[方案和验收](Recommendations.md#r17) · [交互卡片](ArchitectureReport.html#R17)

RayTracedDiffuseGIValidationDX12 的注册只看 Windows、DX12 编译选项和 ShaderCompiler 目标，却归入普通 qualification。执行时无条件要求硬件和 RT pipeline。

当前工作树新增选择关系。提取真实 guard、标签和预设过滤器运行隔离 CMake/CTest，用可控命令模拟设备是否满足。实际已有 Debug 测试清单也含该标签。未观察远程 runner 的硬件及结果。

**实测或可重算记录**　DX12=ON 时模拟无 DXR 和有 DXR 均选中 RTGI，退出码分别为 8 和 0。DX12=OFF 仅选 portable，退出 0。

**期望与反例**　通用矩阵在受支持的最低配置下运行。硬件测试进入有明确能力要求且验证非空的专用入口，仍然硬失败于设备不合格。

```powershell
py -3 -B "$p/probe-nightly-rtgi.py" .
```

**源码摘录**　[`Tests/CMake/QualificationTests.cmake:3–10`](../Tests/CMake/QualificationTests.cmake#L3)

```text
    3  if(WIN32 AND RVX_ENABLE_DX12 AND TARGET RVX_ShaderCompiler)
    4      # Buildable in developer configurations, but never selected by a generic
    5      # raster/native lane that may intentionally use a software adapter.
    6      rvx_add_gtest(
    7          NAME RayTracedDiffuseGIValidationDX12
    8          LANE qualification
    9          SOURCES RayTracedDiffuseGIValidation/main.cpp
   10          LIBS RVX::Core RVX::RHI_BackendFactory RVX::ShaderCompiler ${RVX_ALL_BACKENDS}
```

**关联路径**

- [`Tests/CMake/QualificationTests.cmake:3–10`](../Tests/CMake/QualificationTests.cmake#L3)
- [`Tests/RayTracedDiffuseGIValidation/main.cpp:16–23`](../Tests/RayTracedDiffuseGIValidation/main.cpp#L16)
- [`.github/workflows/nightly.yml:16–21`](../.github/workflows/nightly.yml#L16)
- [`.github/workflows/nightly.yml:88–100`](../.github/workflows/nightly.yml#L88)
- [`CMakePresets.json:1117–1120`](../CMakePresets.json#L1117)
- [`.github/workflows/ci.yml:494–496`](../.github/workflows/ci.yml#L494)

**建议**　显式硬件选项与对应 preset 联动，接入已有硬件工作流。验证新增测试在专用集合必须出现，在普通集合必须缺席。

<a id="r18"></a>
## R18　录制入口头文件同时承载多类诊断

**P3　·　成本低　·　结构计数**　Render　[方案和验收](Recommendations.md#r18) · [交互卡片](ArchitectureReport.html#R18)

RenderPassRecordContext.h 同时带入多类 pass 统计、输入快照、结果与内联装配。修改某一诊断也会扩大文本包含集合。这里有可测范围，尚无增量编译秒数证据。

最近 120 个提交该路径出现 23 次。源码 include 传递图表明它在 Render 内具有较大修改影响面。纯移动类型到另一个仍被同样包含的头不会改善影响面。

**实测或可重算记录**　直接包含者 28 个文件 · 反向触达 48 个翻译单元 · 可达 109 个项目文件。对照 SceneRenderer.h 仅反向触达 4 个。

**期望与反例**　日常修改独立证据格式时，只重编真正消费该格式的目标。录制热路径不增加查表、虚调用或分配。

```powershell
py -3 -B "$p/topology.py" includes
```

**源码摘录**　[`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:21–28`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L21)

```text
   21  #include "Render/Renderer/RenderDrawPlan.h"
   22  #include "Render/Renderer/RenderScene.h"
   23  #include "Render/Renderer/ViewData.h"
   24  #include "Render/RenderUploadWorkDiagnostics.h"
   25  #include "Render/RenderDiagnostics.h"
   26  #include "Render/Submission/RenderInstanceBatchPlan.h"
   27  #include "Render/Submission/OpaqueRasterSubmission.h"
   28  #include "Render/Visibility/RenderVisibility.h"
```

**关联路径**

- [`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:21–28`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L21)
- [`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:174–179`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L174)
- [`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:1888–1895`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L1888)
- [`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:2152–2161`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L2152)
- [`Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h:2720–2730`](../Source/Runtime/Render/Include/Render/Passes/RenderPassRecordContext.h#L2720)

**建议**　选择单个低频诊断做增量编译 A/B。只有当使用方能去掉真实 include 时，才把格式化或聚合实现在私有 cpp 收口，保留录制所需的紧凑值。
