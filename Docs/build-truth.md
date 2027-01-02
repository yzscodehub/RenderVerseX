# Build Truth

[Runner](../Scripts/run_build_truth.ps1) · [Required suite](../Scripts/run_required_suite.ps1)
· [CI](../.github/workflows/ci.yml) · [Nightly](../.github/workflows/nightly.yml)
· [Weekly](../.github/workflows/weekly.yml)

## Architecture

For an existing Windows Debug build, run the same required suite used in CI.

```powershell
pwsh -NoProfile -File ./Scripts/run_required_suite.ps1 `
    -ConfigurePreset win_x64_debug -BuildPreset win_x64_debug `
    -TestPreset win_x64_debug_architecture -Configuration Debug `
    -BuildDir build/win_x64_debug -BuildTarget RVXValidationArchitecture `
    -RequiredLabel lane.architecture -BaseRef master -SkipConfigure
```

Reports and JUnit files live under `build/<preset>/BuildTruth/`. Successful
runs publish immutable `BuildTruth.<runId>.json` or `RequiredSuite.<runId>.json`
receipts under `build/Verification/`. CI archives these by job. The latest
pointer can change between runs. Use the run ID and SHA-256 for a stable reference.

## Windows Debug

```powershell
./Scripts/run_build_truth.ps1 `
    -ConfigurePreset win_x64_debug `
    -BuildPreset win_x64_debug `
    -LaneTestPresets "win_x64_debug_architecture,win_x64_debug_unit,win_x64_debug_integration,win_x64_debug_native" `
    -BuildDir build/win_x64_debug `
    -Configuration Debug `
    -BaseRef master `
    -RequiredNativeBackend DX12
```

## Render evidence

Only offline capture and comparison tools that check registered runs need
`build/Verification/RenderEvidence.json`. The [index reader](../Scripts/render_evidence.py)
accepts `RVX.RenderEvidence` version 1. The `verification` array records run IDs,
commands and expected artifacts. The `evidence` array links each result to
its `verificationId`, command, exit code, artifact and SHA-256.

`python Scripts/render_evidence.py <capture-manifest.json> ...` assembles
existing manifests into a new local index. It refuses duplicate IDs and
existing outputs. Ordinary builds, Architecture and Shipping suites need no index.

## Archived DX12 experiment recipes

The standalone probe experiment is registered only in the Windows DX12
hardware ray-tracing configuration. It has its own internal test preset,
label and target. It leaves the one-case transport selector unchanged.
A clean checkout also needs the local, Git-ignored room inputs
`assets/models/grey-white-room/living_room_extended.gltf` and
`assets/models/grey-white-room/living_room.bin`. The fixture checks the
[expected hashes](../Samples/RenderVerseSamples/Tools/analyze_probe_grid.py).
The [pinned asset fetcher](../Scripts/Assets/fetch_grey_white_room.ps1) is a
separate network operation. The qualification suite never downloads assets.
On an existing configured tree, use the following command.

```powershell
./Scripts/run_required_suite.ps1 `
    -ConfigurePreset win_x64_gfx24_hardware_rt_release `
    -BuildPreset win_x64_gfx24_hardware_rt_release `
    -TestPreset win_x64_gfx24_hardware_rt_release_probe_visibility `
    -BuildDir build/win_x64_gfx24_hardware_rt_release -Configuration Release `
    -BuildTarget RVXValidationSuiteProbeVisibility `
    -RequiredLabel suite.probe-visibility -ExpectedTestCount 1 -BaseRef master
```

The fixture checks the pinned room inputs and builds its opaque triangle list
locally. The hardware test requires DXR, GPU timestamps and the debug layer.
It gates both exact visibility variants on quality and fallback behavior.
The two sparse directional estimates and the GPU times are diagnostic.
Set `RVX_PROBE_DUMP=1` only for a separate verbose CTest readback.
The same selector also runs extended shelf, oblique and moving screen
cases. The CPU reference uses logical ticks and injected
presentation outcomes after fenced GPU completion. Set `RVX_PROBE_REVERSE=1` to swap
the order of paired spatial and readback comparisons for a separate run.
The receiver-space tests require the CPU/GPU reduction paths to select
identical sites and enforce the numerical and temporal acceptance checks.
The original lower-density candidates remain diagnostic in these new cases.

The same test additionally requires a 2560x1440 Win32 swap chain and
a native Graphics timeline. The resident probe trial
records DXR and compute passes through RenderGraph, presents a diagnostic
receiver patch and compares the first and fourth qualified reads in each
of 38 layouts. It checks abort, rejection, late presentation, intensity,
invalidation and recovery from invalid GPU output. Only the test consumer
reads full fields. The fixed path polls one four-byte result per solve.
The adaptive trial also measures classification,
compaction and one guarded overlapping batch. Classification returns one
four-byte status/count. Refinement requires one more four-byte status.
A process records 532 edits across 19 layouts and four schedules, checking
each receiver against a separately reduced reference. RVX_PROBE_REVERSE=1
also reverses the rotating schedule order. Present-return and GPU times
are diagnostic. The measurements include the qualification draw.
This does not qualify interactive scene lighting or frame time.

**Opt-in G2.7 Hero camera experiment**

The camera study is an isolated Windows DX12
experiment. It reuses the local VS 2022 Release build logs, libraries and
cooked-sample objects. It does not replace the ordinary executables, alter
the installed shader package or register a new default CTest. The current
scripts expect the existing win_x64_release tree, matching cooked room and
manifest, RVXCook, Windows SDK DXC, and the pinned room.bin produced by the
hardware probe suite above. Use Python 3.11+ with NumPy for the analysis.
Use new output tags for every run under build/G27. Run from the repository root.

```powershell
$lab = "Tests/ProbeVisibilityValidation/RoomCamera"
python -B "$lab/cook.py" shaders-a
python -B "$lab/build.py" host-a
foreach ($seed in 2603,9457,17389,42131) {
    $arms = if ($seed -in 2603,17389) { 0,1 } else { 1,0 }
    foreach ($apply in $arms) {
        python -B "$lab/run.py" host-a shaders-a "paired-a-$seed-$apply" $seed 1 $apply
        if ($LASTEXITCODE) { throw "Camera capture failed" }
    }
}
python -B "$lab/analyze.py" results-a paired-a host-a shaders-a
python -B "$lab/run.py" host-a shaders-a shadow-a1 2603 1 0 1
python -B "$lab/run.py" host-a shaders-a shadow-a2 2603 1 1 1
python -B "$lab/run.py" host-a shaders-a shadow-a3 2603 1 1 2
python -B "$lab/wall.py" shadow-results-a host-a shaders-a shadow-a
```

The last three positional switches after the seed select ECS light changes,
application of probe lighting, and optional partition mode. Mode 1 adds
the shadow-only test divider. Mode 2 also rejects mixed black/lit cells.
Omitting the partition argument uses the original room. A separate
`cook.py` run with `--no-present-clamp` isolates display history clipping.
Always pair the instrumented host with these isolated shader packages.
The diagnostic buffer ABI differs from stock. Compare all 120 logical
frames and the final matched capture. Unchanged optical counters alone
do not prove the display consumed the replacement. The lookup does not
eliminate the parallel G1 reference rays or qualify arbitrary views.

**G2.7.1 local temporal qualification**

The temporal study uses the same prerequisites
as G2.7. Use one new host for all three arms. This preserves the same physical
camera cut and probe invalidation rules. The default invocation of
`temporal_suite.py` prints the 31 capture commands and the offline check.
Add `--run` to execute them serially. The output tags must be new.

```powershell
$lab = "Tests/ProbeVisibilityValidation/RoomCamera"
python -B "$lab/cook.py" temporal-stock
python -B "$lab/cook.py" temporal-local --temporal residual
python -B "$lab/build.py" temporal-host
python -B "$lab/temporal_suite.py" study temporal-host temporal-stock temporal-local --run
```

Results are written to build/G27/study-metrics.json. Captures use the
ordinary single-frame recipe, or a separate exact presentation witness for
each tick from 16 to 119. The latter includes frame identity, camera data,
TAA history evidence and a 140 by 112 RGB crop. This mode is for quality
comparisons only. The contact area and alpha convention are specific to
the isolated RawDiffuse qualification. Do not deploy its shaders as a
replacement for the sample or shipping packages.

**Opt-in G2.8 Northline RGB spot qualification**

The Northline study requires the configured
Windows Release tree and its current cooked sample objects, local SDK,
RVXCook, the pinned RoadsideStationCooked package, a DXR hardware adapter
and the debug layer. From the checkout root use Python 3.11+ with NumPy.
The plan is read-only by default. With `--run`, a fresh prefix isolates
the paired shader packages, test host and 13 captures under build/G28.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/suite.py baystudy --run
```

The test host links the regular graph compiler, and changes the selected
sample, driver, diffuse GI and RT pipeline translation units in local copies.
Its shader bindings differ from the stock host. Never install the
experimental package in a stock build. The output baystudy-verified.json
includes per-channel optical checks, generation reuse and GPU intervals.
The test explicitly counts and omits transmission and unsupported clearcoat
bounce paths. Do not infer full-scene GI or FPS from this diagnostic.

**Opt-in G2.9.1 Northline receiver coverage**

Use the G2.8 prerequisites above. Allow at least 15 GiB for a new run
including the per-frame audit records. The command below prints the ordered
commands. Append `--run` to execute the [coverage matrix](../Tests/ProbeVisibilityValidation/Northline/coverage_suite.py).

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/coverage_suite.py multibay
```

Use a fresh prefix. The isolated 2K host, six DX12 shader packages and
54 captures stay under `build/G291`. The replay writes
`build/G291/multibay-results.json`. A passing run needs at least one
acceptable layout per panel. Individual layouts may still fail. Read
`eligible`, each panel's `layouts` and `highSample` before drawing conclusions.
The G2.9.1 study covers static receivers, the
selected lamp and 120 ticks. Report trace, reduction and composition times
separately from end-to-end frame budgets. This optional study does not
replace the RTGI transport or probe visibility suites.

**Opt-in G2.9.2 moving occluder**

The tool-cart study uses the same DX12
hardware and cooked assets as G2.9.1. Run from the checkout root. Leave
10 GiB free for new output and choose a fresh prefix. This prints the plan.
Append `--run` to execute it. Omit `--stills` to skip the two parked controls.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/motion_suite.py carttrial --stills
```

The 28 measured captures include four high-sample seam references. The
independent B-pose controls respect the sample manifest's capture ticks.
The replay writes `build/G292/carttrial-results.json`. Treat the measured
occlusion, disocclusion, GPU intervals and probe delays as specific to
these two rigid translations, camera and light. No Vulkan, full-frame FPS,
default GI, or general camera motion claim follows from this run.

**Opt-in G2.9.3 finite-segment material qualification**

Use the Northline DX12 prerequisites above, Python 3.11+ with NumPy, a
fresh prefix and at least 8 GiB free. This prints the [ordered matrix](../Tests/ProbeVisibilityValidation/Northline/layer_suite.py).
Append `--run` to execute the isolated static reference experiments.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/layer_suite.py thintrial
```

The three variants under `build/G293` stop at unsupported materials, allow
one actual thin layer, or test one uncovered fraction on the lamp segment.
The output `thintrial-results.json` separates 12 controlled rays per tick
from the measured receiver paths. The capture log records which cases were hit. The capture never installs a
shader, changes stock material handling or enables GI by default.

**Opt-in G2.9.4 swept-volume and exact-pose checks**

Use the moving Northline prerequisites, the repo root and a fresh prefix.
Plan for at least 8 GiB free. This prints the commands. Append `--run` to
build the standalone host, capture and validate.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/reuse_suite.py returntrial
```

The captures share G2.9.2's ABI and live in `build/G292/returntrial-*`.
Reports are in `build/G294/returntrial-risk.json` and
`build/G294/returntrial-returns.json`. The optional historical cross-check
in the study requires the same archived
G2.9.2 host, its acceptance file and original motion evidence. On that
checkout only, replay its diagnostic set to a new name with the command
below. A fresh qualification does not need the historical baseline.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/sweep_analysis.py sweep crosscheck --baseline study
```

**Opt-in G2.9.5 Northline frame budget**

Use the G2.9.2 dependencies, ready Release inputs and a fresh prefix.
This dry run prints both audit and timing commands. Append `--run`
to produce six full-audit controls, six compact captures and the 32
benchmarks. The new-prefix path does not require historical captures.

```powershell
python -B Tests/ProbeVisibilityValidation/Northline/budget_suite.py trial
```

The measurement protocol binds 60 engine
warmup frames and 120 measured frames to official benchmark series,
per-run qualification and independent completion checks. Full-audit
controls use `build/G292`. The compact controls and benchmark runs use
`build/G295`. Inspect `trial-matched.json` and `trial-real.json`. A valid
measurement may miss a budget. Check all individual runs before claiming
qualification. The independent historical four-scene comparison in
`budget_stock.py` requires the original pinned G28 stock archive.

Weekly uses a hermetic `R7Triangle` ModelViewer fixture and runs the
`suite.weekly-soak` contract for DX12, Vulkan, and Metal. That contract requires
120 warm-up plus 9,880 observation frames and at least 300,000 ms.
`Scripts/check_ci_workflows.py` and its self-tests keep the workflow, preset,
and runtime soak contracts synchronized and fail closed on missing jobs.
