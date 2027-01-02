# 文档导航

## 设计

| 文档 | 内容 |
| --- | --- |
| [目标与边界](architecture/goals.md) | 要做到什么，不做什么，三个版本怎么算完成 |
| [架构总览](architecture/overview.md) | 分层、模块、现状和目标的差距 |
| [一帧与线程](architecture/frame.md) | 从输入到呈现的步骤，工作分给哪些线程 |
| [渲染](architecture/rendering.md) | 多条渲染路径、光追、GI 和虚拟几何怎样配合 |
| [场景与资源](architecture/scene-and-resources.md) | ECS、场景提取、资源加载和释放 |
| [模块扩展](architecture/modules.md) | 以后怎样加入物理、音频这类可选模块 |
| [决策记录](decisions/README.md) | 已经定下的选择和理由 |
| [路线图](roadmap.md) | 现在做什么，接下来做什么 |

## 使用

| 文档 | 内容 |
| --- | --- |
| [验证](build-truth.md) | 本机和 CI 的验证命令 |
| [烘焙资源](rvxcook-workflow.md) | `RVXCook` 的用法 |
| [出货验证](shipping-validation.md) | 出货版的检查 |
| [测试场景](../Samples/Scenes/README.md) | 场景文件的格式和要求 |
| [样例](../Samples/RenderVerseSamples/README.md) | 展示场景和样例程序 |

## 清单

[能力清单](engine-capabilities.json) 记录每个功能的实现状态，[模块清单](module-boundaries.json)
规定模块之间允许的依赖（[检查脚本](module-boundaries.md)）。两者都由脚本检查。

2027 年 1 月整理之前的文档、实验脚本和已移出的模块，保存在标签 `archive/full-engine-2027-01`。
