# 模块扩展

状态：已确认，2027-01-02，见[决策 0015](../decisions/0015-module-interface.md)。按[路线图](../roadmap.md) 4.6 实施。

## 目标

**加入或移除一个可选模块，只改它自己的目录和应用的装配代码，不改 Engine、Scene、ECS 和 Render。**

粒子和水先用这套接口，以后的物理、音频也走同一条路。动画、资源、相机属于核心，不做成模块。
植被和地表也属于核心：它们是普通网格，只是材质会随风摆动，或按高度混合贴图。

## 已确认的选择

| 问题 | 决定 | 代价 |
| --- | --- | --- |
| 模块怎样加入 | 编译时链接，应用里一行代码装配 | 不能在运行时加载插件 |
| 怎样画 | 沿用渲染器已有的 `IRenderFeature`，或者往已有的绘制列表里提交 | 模块要声明自己读写哪些渲染资源 |
| 粒子和玻璃怎样排序 | 按发射器整体的距离，和玻璃一起从远到近 | 玻璃插在一团烟中间时仍然不准 |
| 动画算不算模块 | 不算，它属于核心 | 不需要角色的应用也带着它 |

## 现状为什么做不到

2027-01-02 统计，核心代码里有约 2200 行直接写着粒子、水、地形、植被或物理的名字，分布在 68 个文件。
物理已在 4.7 移出，其余的还在：

| 写死的位置 | 每加一个模块要改的地方 |
| --- | --- |
| `CleanupDomain`、`VisitCleanupFragments` | 加一个固定的位，登记它的片段 |
| `WorldEcsRuntimeComposition` | 创建、注册、诊断、两处收尾检查，同样的代码抄一遍 |
| `SceneFeatureSnapshotStore`、提取器、`RenderSceneDatabase` | 为它的数据各加一套存储、比较、增删和校验 |
| `RenderFeatureChannelId`、`PassPriority` | 加编号，决定画在哪一步 |

## 接入方式

应用启动时写明用哪些模块。不自动注册，也不支持动态加载。

```cpp
Engine engine(std::move(dependencies));
engine.AddModule(std::make_unique<ParticleModule>());
engine.AddModule(std::make_unique<WaterModule>());
engine.Initialize();      // 缺少必需的模块时失败，并说明缺什么
```

模块分两部分，都在主线程。渲染部分不另设接口，用渲染器已有的 `IRenderFeature`：

| 部分 | 生命周期 | 做什么 |
| --- | --- | --- |
| `IModule` | 和 Engine 相同 | 声明自己需要什么、提供什么 |
| `IWorldModule` | 每个 World 一个 | 处理器，片段对应的运行时对象。不需要就不写 |

```cpp
class IModule
{
public:
    virtual ~IModule() = default;
    virtual ModuleInfo GetInfo() const = 0;                // 名字，必需和可选的模块
    virtual void Register(ModuleRegistry& registry) = 0;   // 只登记自己有什么，不查找别人
    virtual bool Start(ModuleServices& services) { return true; }   // 全部登记完之后，按依赖顺序
    virtual void Stop() {}                                          // 按启动的相反顺序
    virtual std::unique_ptr<IWorldModule> CreateWorldModule(WorldModuleContext& world) { return nullptr; }
};

class IWorldModule
{
public:
    virtual ~IWorldModule() = default;
    virtual void RegisterProcessors(ProcessorRegistrar& processors) = 0;
    /** 这些实体要销毁了。收尾完成的逐个确认，没确认的下一帧再问。 */
    virtual void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt) = 0;
};
```

`Register` 里能登记三种东西，其他事情引擎不需要知道：

| 登记 | 例子 |
| --- | --- |
| `registry.Own<ParticleEmitter, ParticleState>()` | 这些片段归我，销毁前问我 |
| `registry.AddRenderFeature(...)` | 我自己的渲染步骤，在渲染线程创建 |
| `registry.Provide<ISceneRaycast>(...)` | 给其他模块和应用用的服务。在 `Start` 里取，没有就返回空 |

只有模块自己才看得懂的片段，在类型里写 `static constexpr bool needsModule = true;`。
没装配它的模块时，添加这种片段会立刻失败并说明原因。

处理器只能按阶段排序，不能写其他模块的处理器名字，否则两个模块又绑在一起了。

## 数据怎样到渲染

```text
IWorldModule ──Publish<T>(实体, 版本, 值)──▶ 通道 ──随每一帧的数据──▶ IRenderFeature 里 Get<T>()
  主线程，Feature 阶段                    引擎只搬运，不看内容                渲染线程
```

- 值的类型就是通道的标识，不用登记。值能复制。河流水面的顶点这类长度不定的数据，
  放进只读的共享数据块，值里只放引用。
- 每帧发布这一帧要显示的实体，没发布的就不显示，所以不需要“移除”，也不会漏掉。
- 有没有变化看版本，用 ECS 已有的写入版本号相加就行。版本没变就不重新生成值。
- 一个通道在一帧里的内容整份不可变，没有变化的帧共用同一份。两个线程之间不需要逐项的增删消息、
  修订记录和重放，这些现在每个模块各有一套。

## 怎样画

两种方式，按需要选，也可以都用：

| 方式 | 适合 | 谁用 |
| --- | --- | --- |
| 往已有的列表提交绘制：深度、阴影、不透明、透明 | 普通几何体，以及要和其他物体一起排序的 | 粒子 |
| 写一个 `IRenderFeature`，声明读写哪些资源 | 需要自己的 Pass | 水、河流、调试画线 |

先后顺序由声明的读写关系决定，不靠优先级数字。没有声明先后的，模块的步骤排在不透明之后、透明之前。
要和玻璃一起排序的，用 `RenderGraphBlackboard::SubmitTransparentDraw` 提交，不需要自己的 Pass。
深度快照按需生成，要读它的步骤在 `NeedsSceneDepthSnapshot` 里说明。透明列表由渲染器从远到近统一排序，
这就解决了现在粒子和玻璃先后顺序不对的问题。

`IRenderFeature` 已有注册、依赖检查、硬件要求和退化方案，水和粒子现在却绕开它，直接写在公共代码里。

## 核心要改的地方

1. **销毁。** 引擎给每个登记了片段的模块分配一个标识，取代 `CleanupDomain` 枚举，并记录谁还没确认。
   添加没人负责的片段当场报错，而不是销毁时一直等。
2. **阶段。** 固定步长内的阶段改叫步前、步中、步后。`ProcessorPhase` 里不再出现模块的名字。
3. **时钟。** 固定步长和每帧最多几步成为引擎配置，所有模块共用。
4. **运行时对象表。** 现在粒子、水各写了一套“实体对应哪个运行时对象”的表和对账逻辑，
   合成一个公共的工具类，模块只写创建、更新和释放。

## 怎样检验

测试里放一个最小模块 `Tests/Common/MarkerModule.h`，它注册一个片段、一个处理器、一种渲染数据和一个服务，画一个纯色方块。检查：

- 核心目录里搜不到它的名字；
- 一个可选模块都不装配，核心仍能编译、测试仍能通过；
- 启动按依赖顺序，停止按相反顺序，缺少必需的模块时说明缺什么；
- World 销毁时等它收尾，收尾之前实体不回收；
- 两个 World 各有一份，互不影响。

`Tools/modules.py` 去掉 Engine 对可选模块的例外，以后谁再让核心依赖可选模块，检查就失败。

## 实施顺序

1. 固定步长和阶段改名，画面和行为不变。已随 4.7 移出物理时完成。
2. 模块接口、片段归属、公共的运行时对象表，加上最小模块。已完成，在 `Source/Runtime/ModuleApi`。
3. 通用渲染通道，允许模块登记 `IRenderFeature`，加上最小模块的绘制。已完成。
4. 水接入，改写成 `IRenderFeature`，验证自己的 Pass。已完成，场景是 `waterside`。
5. 粒子接入，验证透明列表的排序。已完成，场景是 `fire-and-smoke`。
6. 风和地表归入核心的材质，河流并入水模块，去掉 `Nature` 模块。已完成，场景是 `wind` 和 `river`。
7. 一次删掉旧的固定通道和只用它的旧样例，包括已经没人用的地形通道。
   四种数据走的是同一批代码，逐个删要把同样的地方改四遍。

第 1–3 步属于 4.6，第 4、5 步属于 4.8，第 6、7 步属于[路线图](../roadmap.md)的 4.10 到 4.12。
