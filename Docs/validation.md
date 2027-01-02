# 验证

日常只用一个入口：

```
python Tools/rvx.py check
```

它依次检查改动代码的格式、编译、渲染固定画面、运行测试，最后和基线对比，约 6 分钟。需要先设置 `VCPKG_ROOT`。

| 命令 | 作用 |
| --- | --- |
| `build [目标]` | 编译 Release，默认编译全部验证目标 |
| `test` | 运行四组测试 |
| `capture [画面]` | 渲染 [captures.json](../Tools/captures.json) 里的固定画面 |
| `lint [--fix] [--tidy]` | 检查改动代码的格式、体积和提交说明，`--tidy` 另外运行 clang-tidy |
| `baseline` | 接受最近一次结果作为基线，要求没有未提交的改动，也没有失败 |

结果在 `build/rvx/latest`，基线在 `build/rvx/baseline`。

## 测试分组

每个测试属于一组，用 CTest 标签 `lane.<组名>` 选择。

| 组 | 内容 | 需要显卡 |
| --- | --- | --- |
| `architecture` | 模块依赖、公开头文件、清单 | 否 |
| `unit` | 单个模块 | 否 |
| `integration` | 多个模块配合 | 否 |
| `native` | 在 DX12 和 Vulkan 上实际运行 | 是，窗口不能被完全遮住 |
| `shipping` | 出货版，见[出货验证](shipping-validation.md) | 部分 |

`check` 有几处检查不到：

- `native` 组在 Windows 上只运行 DX12 的测试。改到 `RHI_Vulkan` 时，另外运行
  `build/win_x64_release/Tests/Release/VulkanValidation.exe`。
- 有两个测试需要 PowerShell 7，没有安装时不运行。
- 鼠标键盘操作、窗口最小化和 Linux 编译没有自动测试。

只运行一个测试：

```
ctest --preset win_x64_release_unit -R <名字> --output-on-failure
```

## CI

[CI](../.github/workflows/ci.yml) 在 Windows 上编译，并运行不需要显卡的三组测试。画面和性能只在本机显卡上检查。
