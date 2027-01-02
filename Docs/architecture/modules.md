# 模块扩展

物理、音频、脚本、UI 这类模块目前不在仓库里，以后可能加入。本页规定怎样接入。
接口是设计草图，尚未实现。

## 目标

**加入或移除一个可选模块，只改它自己的目录和应用的装配代码，不改 Engine、Scene、ECS 和 Render。**

这条可以直接检查：测试里放一个最小模块，它注册片段、处理器、资源类型和销毁确认，
并且核心模块不包含它的任何头文件。

## 现状为什么做不到

以提交 `9bbb6245` 为准，Scene、ECS、World、Engine 里直接提到物理、音频或脚本的地方有 340 处，
分布在 18 个文件：

| 写死的位置 | 内容 |
| --- | --- |
| `CleanupDomain` 枚举 | 每个模块占一个固定的位，销毁流程按它等待确认 |
| `ProcessorPhase` 枚举 | 含有 `SceneToPhysics`、`PhysicsSimulation` 等阶段 |
| `Scene/ECS/` 下的片段头文件 | 物理、音频、脚本的数据定义在 Scene 里 |
| `WorldFeatureConfig`、`WorldEcsRuntimeCompositionOptions` | 每个模块一个开关或指针 |
| 固定步长 | 取自物理配置 |

## 接入方式

应用在启动时明确写出要用哪些模块。不使用静态对象自动注册，第一版也不支持动态加载。

```cpp
Engine engine(std::move(dependencies));
engine.AddModule<EffectsModule>();
engine.AddModule<PhysicsModule>(physicsConfig);   // 以后加入时，只多这一行
engine.Initialize();
```

模块实现两个接口，一个跟随引擎，一个跟随 World。

```cpp
class IEngineModule
{
public:
    virtual ~IEngineModule() = default;
    virtual ModuleInfo GetInfo() const = 0;                        // 名字和依赖的模块
    virtual bool Register(EngineModuleRegistry& registry) = 0;     // 启动时调用一次
    virtual std::unique_ptr<IWorldModule> CreateWorldModule(WorldModuleContext& context);
    virtual void Shutdown() {}
};

class IWorldModule
{
public:
    virtual ~IWorldModule() = default;
    virtual bool RegisterProcessors(ProcessorRegistrar& registrar) = 0;
    virtual bool IsDrained() const { return true; }                // 销毁 World 前是否已收尾
};
```

模块可以注册下面这些内容，其他事情不需要引擎知道。

| 注册项 | 用途 |
| --- | --- |
| 片段 | 定义在模块自己的头文件里，ECS 不需要事先知道 |
| 处理器 | 声明所在阶段、先后关系和读写的数据 |
| 销毁确认 | 声明哪些片段销毁前需要自己收尾，引擎在注册时分配标识 |
| 资源加载器 | 新的资源类型 |
| 服务 | 供其他模块查询的接口 |
| 渲染功能 | 需要画东西的模块，提供数据格式和对应的渲染功能 |

## 对核心的要求

1. **阶段用通用名字。** 固定步长内分为步前、步中、步后，不出现具体模块的名字。
2. **销毁只等待已注册的模块。** 实体带有无人负责的片段时，在添加片段时报错，而不是销毁时一直等待。
3. **时钟归 Engine。** 固定步长是引擎配置，所有模块使用同一个时钟。
4. **模块之间通过接口协作。** 例如音频需要遮挡信息时，查询“场景射线检测”这个服务接口。
   没有模块提供它，音频就不做遮挡，照常运行。现有的音频模块直接依赖物理模块，不符合这一条。
5. **缺少依赖时启动失败。** 必需的模块没有装配，初始化直接报错并说明缺什么。

## 用两个例子检验

| | 物理 | 音频 |
| --- | --- | --- |
| 片段 | 刚体、碰撞体、物理状态 | 发声体、听者、播放状态 |
| 处理器 | 步前写入场景变化，步中模拟，步后写回变换 | 变换更新之后同步位置和播放请求 |
| 销毁确认 | 移除刚体 | 停止播放，归还声音 |
| 资源类型 | 碰撞网格 | 音频片段 |
| 提供的服务 | 场景射线检测 | 无 |
| 使用的服务 | 无 | 射线检测，可选 |
| 线程 | 使用工作线程 | 自己的设备回调线程，通过队列交换数据 |
| 渲染功能 | 调试画线，可选 | 无 |

两个模块都不需要修改引擎核心，说明上面的注册项够用。加入新模块时先填这张表，
填不进去再考虑扩展接口。

## 目录

```text
Source/Runtime/<模块>/
  Include/<模块>/    公开接口、片段、配置、模块类
  Private/           实现
  CMakeLists.txt     逻辑部分和场景桥接各一个构建目标
```

逻辑部分不依赖 Scene，可以单独测试。场景桥接负责在 ECS 和逻辑之间搬运数据。

## 第一批使用者

粒子、水和植被先改用这套机制接入。它们现在就在用，能立刻检验接口是否合适，
不必等到物理或音频加入时才发现问题。
