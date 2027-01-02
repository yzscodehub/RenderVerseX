# 架构总览

本页描述目标结构，文末列出和现有代码的差距。

## 分层

上层可以依赖下层，反过来不行。

```text
应用              样例、启动器、测试：决定装配哪些模块
可选模块          粒子、水、植被，以后的物理、音频等
Engine            主循环、模块装配、场景到渲染的数据提取
RenderPipeline    编排一帧，选择渲染路径
RenderFeatures    阴影、AO、反射、GI、后处理，彼此不依赖
RenderCore        GPU 场景、材质、管线      |  Scene、Resource、Animation
RenderGraph       依赖、屏障、临时资源      |  ECS
RHI               DX12（主要）、Vulkan
Core  Geometry  HAL
```

## 几条固定的边界

1. **渲染不认识场景。** 两边只通过 `RenderContracts` 里的数据通信。
2. **引擎核心不认识可选模块。** Engine、Scene、ECS、Render 不包含任何可选模块的头文件，见[模块扩展](modules.md)。
3. **所有 GPU 工作都经过 RenderGraph。** 功能代码不直接提交命令，也不直接创建后端对象。
4. **出货版只读烘焙好的资源和着色器。** 导入和编译只存在于开发工具里。
5. **诊断不进出货版。** 截图、取证和性能采集放在 RenderDiagnostics，不链接也能运行。

## 目标模块

| 模块 | 职责 | 来自现有的 |
| --- | --- | --- |
| Core、Geometry、HAL、ECS | 基础类型、几何算法、窗口与输入、实体存储 | 同名模块 |
| Scene | 场景运行时、变换、空间索引、相机 | Scene、World |
| Resource | 资源加载、缓存、流送、释放 | ResourceRuntime、AssetContracts、ResourceSceneAdapters |
| Animation | 骨骼动画 | Animation、AnimationSceneAdapters |
| Effects | 粒子、水、植被和河流 | Particle、Water、Nature |
| RHI、RHI_DX12、RHI_Vulkan | 图形接口和后端 | 同名模块、RHI_BackendFactory |
| Shader | 着色器程序的接口和加载 | ShaderContracts、ShaderRuntime |
| RenderContracts | 场景和渲染之间的数据格式 | 同名模块 |
| RenderGraph、RenderCore、RenderFeatures、RenderPipeline、RenderDiagnostics | 见[渲染](rendering.md) | Render |
| Engine | 主循环、模块装配、数据提取 | Engine、RuntimeServices、RenderExtraction |
| ShaderCompiler、AssetPipeline、DebugTools | 开发工具 | 同名模块、AssetImport、ResourceSource |

## 和现有代码的差距

以第 4 步中途的提交 `d32e1313` 为准。

| 方面 | 现状 |
| --- | --- |
| 模块数量 | 清单里有 37 个，目标约 24 个 |
| Render | 约 22 万行，公开 147 个头文件，引擎、工具和样例直接用到 8 个 |
| `SceneRenderer.cpp` | 9313 行，混合了帧接收、构图、提交、历史和诊断 |
| 场景适配 | 动画、物理、资源各有单独的适配模块，粒子、水写在自己内部，两种做法并存 |
| 可选模块 | 核心代码里直接写着粒子、水、植被和物理的名字 |
