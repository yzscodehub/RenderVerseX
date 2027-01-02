# RenderVerseX

面向 Windows 和 DX12 的实时渲染引擎，使用 C++20 编写。目标是用一套统一的场景数据，支持 GPU Driven、
Deferred、Forward+、硬件光追、实时全局光照和虚拟几何，并且画面正确性可以验证。

完整目标和不做的事见[目标与边界](Docs/architecture/goals.md)，当前进度见[路线图](Docs/roadmap.md)，
各功能的实现状态见[能力清单](Docs/engine-capabilities.json)。

## 构建

需要 Visual Studio 2022、CMake 3.25 以上和 vcpkg，并把环境变量 `VCPKG_ROOT` 指向 vcpkg 目录。
运行 `Scripts` 下的验证脚本还需要 PowerShell 7。

```powershell
python Tools/rvx.py build      # 配置并构建 Release
python Tools/rvx.py test       # 运行四组测试
python Tools/rvx.py capture    # 渲染全部固定帧
python Tools/rvx.py check      # 以上全部，并和基线对比
python Tools/rvx.py baseline   # 把最近一次的结果设为基线
```

结果写在 `build/rvx`。显卡测试会短暂打开几个很小的窗口，不会抢走焦点。

## 接下来看什么

| 想做的事 | 去哪里 |
| --- | --- |
| 了解引擎怎么设计 | [架构总览](Docs/architecture/overview.md) |
| 运行和截取展示场景 | [样例说明](Samples/RenderVerseSamples/README.md) |
| 修改代码 | [开发约定](CONTRIBUTING.md) |
| 其他文档 | [文档导航](Docs/README.md) |
