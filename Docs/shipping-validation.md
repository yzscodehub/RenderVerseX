# Shipping

[Host and target presets](../CMakePresets.json) · [CI matrix](../.github/workflows/ci.yml)
· [CTest registration](../Tests/CMake/ShippingTests.cmake)

| Evidence | Validator |
| --- | --- |
| Runtime dependency graph | [Target closure](../Scripts/check_shipping_target_closure.py) |
| Consumer imports | [Dynamic dependencies](../Scripts/check_shipping_dynamic_dependencies.py) |
| Cooked package | [Host fixture](../Scripts/run_shipping_fixture.cmake) |
| Presented frames and shutdown | [Evidence checks](../Scripts/check_shipping_evidence.py) |

The smoke scene can present without drawing the cooked mesh. Its receipt alone
cannot establish visual correctness.

## Windows World draw check

The optional [World draw validator](../Tests/Shipping/verify_world_draw.py)
uses the five-test local Shipping lane on a configured tree. It checks the
receipt, commit, source fingerprint, report, JUnit and cooked inputs.

```powershell
pwsh -NoProfile -File ./Scripts/run_required_suite.ps1 `
    -ConfigurePreset win_x64_shipping_release -BuildPreset win_x64_shipping_release `
    -TestPreset win_x64_shipping_release_shipping -BuildDir build/win_x64_shipping_release `
    -Configuration Release -BuildTarget RVXValidationShipping -RequiredLabel lane.shipping `
    -ExpectedTestCount 5 -BaseRef master -SkipConfigure `
    -RequiredEvidence 'Tests/Shipping/ShippingFixtures/Release/shipping-fixture-receipt.json;Tests/Shipping/ShippingFixtures/Release/shipping-smoke.json'
```
