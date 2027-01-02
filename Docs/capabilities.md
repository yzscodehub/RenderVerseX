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
| 粒子 | Particle | 火、烟、火星可用，和玻璃按距离排序。没有贴图、阴影和碰撞 |
| 水 | Water | 波浪、折射、吸收、天空和屏幕空间反射可用。没有水下视角和阴影 |
| 植被、河流 | Nature | 有代码，没有画面检验。风只在直接绘制下起作用 |
| 虚拟几何 | 无 | 只有实验代码 |

“可用”指有测试，或者在固定画面对比里出现。改变状态时同时更新本表。
