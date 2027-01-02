# Shipping

[Host and target presets](../CMakePresets.json) · [CI](../.github/workflows/ci.yml)
· [CTest registration](../Tests/CMake/ShippingTests.cmake)

| Evidence | Validator |
| --- | --- |
| Runtime dependency graph | [Target closure](../Scripts/check_shipping_target_closure.py) |
| Consumer imports | [Dynamic dependencies](../Scripts/check_shipping_dynamic_dependencies.py) |
| Cooked package | [Host fixture](../Scripts/run_shipping_fixture.cmake) |
| Presented frames and shutdown | [Evidence checks](../Scripts/check_shipping_evidence.py) |

The smoke scene can present without drawing the cooked mesh. Its receipt alone
cannot establish visual correctness.

## Run it

```powershell
cmake --preset win_x64_shipping_release
cmake --build --preset win_x64_shipping_release --target RVXValidationShipping
ctest --preset win_x64_shipping_release_shipping --output-on-failure
```

No test checks that the shipping program draws the cooked mesh. To look at it, run
`RVXShippingConsumer.exe` with `--world-draw model`. It writes one image without
the model and one with it next to the report.
