# 功能状态

| 功能 | 模块 | 状态 |
| --- | --- | --- |
| 基础库、窗口与输入 | Core、HAL | 可用 |
| 图形接口 | RHI | DX12 可用。Vulkan 能跑核心场景，不要求光追 |
| 渲染 | Render | 可用：Deferred、Forward+、阴影、AO、反射、后处理 |
| GPU Driven | Render | 可用，但比普通路径慢，见[路线图](roadmap.md)第 6 步 |
| 硬件光追 | Render | 可用：阴影、反射、一次反弹的漫反射 |
| 场景与 ECS | Scene、ECS、World | 可用 |
| 骨骼动画 | Animation | 可用 |
| 资源与着色器烘焙 | ResourceRuntime、ShaderRuntime | 可用 |
| 物理 | Physics | 内置实现可用，计划移出 |
| 粒子 | Particle | 部分可用：和玻璃的先后顺序不对 |
| 水 | Water | 部分可用 |
| 植被、河流 | Nature | 部分可用 |
| 虚拟几何 | 无 | 只有实验代码 |

“可用”指有测试，或者在固定画面对比里出现。改变状态时同时更新本表。
