# RenderVerseX

RenderVerseX is a C++20 game engine foundation. The [capability matrix](Docs/engine-capabilities.json)
links features to implementation status and evidence.

## Local build

The build uses CMake 3.25+, a C++20 toolchain, PowerShell 7 and vcpkg with
`VCPKG_ROOT` set. Platform SDKs depend on the selected backend.

```powershell
cmake --list-presets
cmake --preset win_x64_debug
cmake --build --preset win_x64_debug --target RVXValidationAll
ctest --preset win_x64_debug_architecture --output-on-failure
```

[All platforms and presets](CMakePresets.json) · [Runtime samples](Samples/RenderVerseSamples/README.md)
· [Validation, modules and assets](Docs/README.md)
