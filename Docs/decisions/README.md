# 决策记录

每条记录一个决定，写明背景、决定和影响。已接受的记录不改内容。决定有变化时新增一条，并把旧记录的状态改为“已被 NNNN 取代”。

| 编号 | 决定 | 状态 |
| --- | --- | --- |
| [0001](0001-scope-and-goals.md) | 定位为实时渲染引擎 | 已接受 |
| [0002](0002-reduce-scope.md) | 移出用不到的模块 | 已接受 |
| [0003](0003-platform-and-backends.md) | Windows 和 DX12 优先，Vulkan 降低要求 | 已接受 |
| [0004](0004-pure-ecs.md) | 场景使用纯 ECS | 已接受 |
| [0005](0005-render-stages.md) | 按阶段组织多条渲染路径 | 已接受 |
| [0006](0006-shared-scene-tables.md) | 光栅和光追共用一份场景表 | 已接受 |
| [0007](0007-threads-and-jobs.md) | 帧内任务和加载分开 | 已接受 |
| [0008](0008-optional-modules.md) | 可选模块通过注册接入 | 已接受 |
| [0009](0009-gi-before-virtual-geometry.md) | 先做 GI，再做虚拟几何 | 已接受 |
| [0010](0010-tools-and-validation.md) | 脚本只留一个入口，验证从简 | 已接受 |
| [0011](0011-documentation.md) | 文档只保留少量页面 | 已接受 |
| [0012](0012-simpler-gates.md) | 简化检查规则 | 已接受 |
| [0013](0013-experiments-in-branches.md) | 实验放在单独的分支 | 已接受 |
| [0014](0014-scene-files.md) | 测试场景用数据文件描述 | 已接受 |
| [0015](0015-module-interface.md) | 可选模块通过统一接口加入 | 已接受 |
