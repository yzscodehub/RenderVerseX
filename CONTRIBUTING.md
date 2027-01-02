# 开发约定

## 代码

- 引擎代码放在 `RVX` 命名空间，结尾写 `} // namespace RVX`。头文件用 `#pragma once`。
- 基本类型用 `Core/Types.h` 里的别名，例如 `uint32`、`float32`。
- 成员变量在声明处初始化。独占对象用 `std::unique_ptr`，GPU 资源用 `Ref` 类别名，例如 `RHIBufferRef`。
- 用 `RVX_CORE_ERROR` 这类分模块的宏写日志，用 `RVX_ASSERT`、`RVX_VERIFY` 检查约束。
- 注释说明原因和约束，不复述代码。代码、注释和提交信息用英文，文档用中文。

| 对象 | 写法 | 例子 |
| --- | --- | --- |
| 类、结构体、函数 | PascalCase | `RenderGraph`、`CreateBuffer()` |
| 接口 | `I` 开头 | `IRHIDevice` |
| 局部变量、结构体成员 | camelCase | `bufferDesc` |
| 类的成员变量 | `m_` 开头 | `m_device` |
| 静态成员 | `s_` 开头 | `s_instance` |
| 常量 | `RVX_` 加大写 | `RVX_INVALID_INDEX` |
| 枚举 | `enum class`，写明底层类型 | `enum class RHIBackendType : uint8` |

## 模块

- 公开头文件放 `Include/<模块>/`，其余放 `Private/`。只公开别的模块真正要用的内容。
- 依赖按层规定，例外写在 [modules.json](cmake/modules.json)，由 `python Tools/modules.py` 检查。
- 新增可选模块前先看[模块扩展](Docs/architecture/modules.md)。

## 规模

新文件不超过 1500 行，新函数不超过 150 行。已经超过的旧文件只能变小，修错时最多增加 20 行，新功能写到新文件里。

## 测试

- 测试公开行为，不搜索源码文本，不依赖其他模块的私有头文件。
- 修改渲染结果时附上修改前后的截图。修改性能时附上同一场景、同一配置的前后数据。
- 实验放在 `lab/<主题>` 分支，不进主分支。有长期价值的，整理成工具并加上测试再提交。

## 提交

- 日常开发都在 `develop` 分支，一个提交只做一个功能点。实验除外，见“测试”一节。
- 提交前运行 `python Tools/rvx.py check`。它会检查格式、编译、测试、渲染固定帧，并和基线对比。
- 格式只约束改动的行，用 `python Tools/rvx.py lint --fix` 自动修正。开 PR 前再运行 `lint --tidy`，用 clang-tidy 查可能的错误。
- 画面有意改变时，在提交说明里写明原因，再用 `python Tools/rvx.py baseline` 更新基线。
- 路线图上每完成一步，就用一个 PR 合进 `master`，然后继续在 `develop` 上开发。
- 提交信息写成 `type(scope): subject`，例如 `fix(render): keep depth state after clears`。
  类型有 feat、fix、refactor、perf、style、test、docs、build、ci、chore，由 `lint` 检查。

## 文档

- 一个事实只写在一处。能从代码、清单或 `--help` 得到的内容，不另写文档。
- 设计写进 `Docs/architecture/`，要注明哪些已经实现。重要决定写进 `Docs/decisions/`。
- 进度、实验报告和交接记录放到 Issue 或 PR，不进仓库。
