# 模块扩展

状态：设计稿，等待确认。确认后按[路线图](../roadmap.md) 4.6 实施。

## 目标

**加入或移除一个可选模块，只改它自己的目录和应用的装配代码，不改 Engine、Scene、ECS 和 Render。**

粒子、水、植被先用这套接口，以后的物理、音频也走同一条路。动画、资源、相机属于核心，不做成模块。

## 需要确认的选择

| 问题 | 建议 | 代价 |
| --- | --- | --- |
| 模块怎样加入 | 编译时链接，应用里一行代码装配 | 不能在运行时加载插件 |
| 能画在哪里 | 只有四个固定位置 | 以后有新需求时，要在渲染器里增加位置 |
| 粒子和玻璃怎样排序 | 按发射器整体的距离，和玻璃一起从远到近 | 玻璃插在一团烟中间时仍然不准 |
| 动画算不算模块 | 不算，它属于核心 | 不需要角色的应用也带着它 |

## 现状为什么做不到

2027-01-02 统计，核心代码里有约 2200 行直接写着粒子、水、地形、植被或物理的名字，分布在 68 个文件。

| 写死的位置 | 每加一个模块要改的地方 |
| --- | --- |
| `CleanupDomain`、`VisitCleanupFragments` | 加一个固定的位，登记它的片段 |
| `WorldEcsRuntimeComposition` | 创建、注册、诊断、两处收尾检查，同样的代码抄一遍 |
| `SceneFeatureSnapshotStore`、提取器、`RenderSceneDatabase` | 为它的数据各加一套存储、比较、增删和校验 |
| `RenderFeatureChannelId`、`PassPriority` | 加编号，决定画在哪一步 |
| `ProcessorPhase` | 阶段名里直接写着 `SceneToPhysics`、`PhysicsSimulation` |
| 固定步长 | 取自物理配置 |

## 接入方式

应用启动时写明用哪些模块。不自动注册，也不支持动态加载。

```cpp
Engine engine(std::move(dependencies));
engine.AddModule(std::make_unique<ParticleModule>());
engine.AddModule(std::make_unique<WaterModule>());
engine.Initialize();      // 缺少必需的模块时失败，并说明缺什么
```

模块最多有三部分，用不到的不写：

| 部分 | 生命周期 | 所在线程 | 做什么 |
| --- | --- | --- | --- |
| `IEngineModule` | 和 Engine 相同 | 主线程 | 声明自己需要什么、提供什么 |
| `IWorldModule` | 每个 World 一个 | 主线程 | 处理器，片段对应的运行时对象 |
| `IRenderModule` | 和渲染器相同 | 渲染线程 | 把数据画出来 |

```cpp
class IEngineModule
{
public:
    virtual ~IEngineModule() = default;
    virtual ModuleInfo GetInfo() const = 0;                    // 名字，依赖的模块
    virtual void Register(ModuleRegistry& registry) = 0;       // 启动时调用一次
    virtual std::unique_ptr<IWorldModule> CreateWorldModule(WorldModuleContext& world) { return nullptr; }
    virtual std::unique_ptr<IRenderModule> CreateRenderModule() { return nullptr; }
};

class IWorldModule
{
public:
    virtual ~IWorldModule() = default;
    virtual void RegisterProcessors(ProcessorRegistrar& processors) = 0;
    virtual bool Release(ECS::EntityHandle entity) = 0;        // 实体要销毁了。收尾完成才返回 true
};
```

`Register` 里能登记四种东西，其他事情引擎不需要知道：

| 登记 | 例子 |
| --- | --- |
| `registry.Own<ParticleEmitter, ParticleState>()` | 这些片段归我，销毁前问我 |
| `registry.AddRenderChannel<ParticleRenderItem>()` | 我有这种数据要交给渲染 |
| `registry.AddLoader(...)` | 新的资源类型 |
| `registry.Provide<ISceneRaycast>(...)` | 给其他模块用的服务。对方用 `Find` 取，可能没有 |

## 数据怎样到渲染

```text
IWorldModule  ──Publish(实体, 值)──▶  通用通道  ──▶  RenderScene  ──▶  IRenderModule
   主线程                          引擎只搬运，不看内容                     渲染线程
```

通道里的类型必须能复制、能比较、不含指针，编译时检查。引擎按实体保存，没变化的不重复发送，
实体销毁时自动移除。增删、比较、版本号和校验只写一份，代替现在每个模块一套的代码。

## 画在哪一步

模块不能随意插队，只能从固定的几个位置里选：

| 位置 | 方式 | 谁用 |
| --- | --- | --- |
| 深度、阴影、不透明 | 在渲染器已有的 Pass 里提交绘制 | 植被、地表 |
| 不透明之后 | 添加自己的 Pass，能读场景颜色和深度 | 水 |
| 透明 | 把每个绘制连同距离交给统一的列表，由渲染器从远到近排序 | 粒子 |
| 调试 | 添加自己的 Pass，画在最后 | 物理画线 |

透明绘制统一排序，就解决了现在粒子和玻璃先后顺序不对的问题。

## 核心要改的地方

1. **销毁。** 引擎给每个登记了片段的模块分配一个标识，取代 `CleanupDomain` 枚举。
   添加没人负责的片段当场报错，而不是销毁时一直等。
2. **阶段。** 固定步长内的阶段改叫步前、步中、步后。`ProcessorPhase` 里不再出现模块的名字。
3. **时钟。** 固定步长和每帧最多几步成为引擎配置，所有模块共用。
4. **运行时对象表。** 现在粒子、水各写了一套“实体对应哪个运行时对象”的表和对账逻辑，
   合成一个公共的工具类，模块只写创建、更新和释放。

## 怎样检验

测试里放一个最小模块，它注册一个片段、一个处理器、一种渲染数据和一个服务，画一个纯色方块。检查：

- 核心目录里搜不到它的名字；
- 不装配它，其他一切照常；
- World 销毁时等它收尾，收尾之前实体不回收；
- 两个 World 各有一份，互不影响。

`Tools/modules.py` 去掉 Engine 对可选模块的例外，以后谁再让核心依赖可选模块，检查就失败。

## 实施顺序

1. 固定步长和阶段改名，画面和行为不变。
2. 模块接口、片段归属、公共的运行时对象表，加上最小模块。
3. 通用渲染通道，加上最小模块的绘制。
4. 水接入，验证“不透明之后”。
5. 粒子接入，验证透明排序。
6. 植被、地表和河流接入，删除旧的固定通道，包括已经没人用的地形通道。

第 1–3 步属于 4.6，第 4–6 步属于 4.8。
