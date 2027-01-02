# Real scene showcases

See the [implementation status for milestones M0 through M7](UPGRADE_PLAN.zh-CN.md) for the iteration
order and the separate quality and timing criteria.

Use `RenderVerseSamplesCooked` with one of the four scene IDs below.
The host opens the hero camera for each scene. Each package has a catalog
and a copy of the scene manifest beside the executable under `Assets`.
After updating the executable, re-stage Bistro and Northline for their v2
cameras and lighting. A previously staged package still contains its old
bookmarks. The capture tool rejects stale visual contract versions.

Run the following examples from the repository root after staging the selected
package. The development samples and four core cooked tests remain separate.

```powershell
$bin = 'build/win_x64_debug/Samples/RenderVerseSamples/Debug'
$shaders = (Resolve-Path 'build/win_x64_debug/Tests/Fixtures/Gfx25CandidateShaders/DX12').Path
& "$bin/RenderVerseSamplesCooked.exe" --sample bistro-showcase --backend dx12 --pipeline deferred --quality high --render-path direct --cooked-shader-root $shaders
```

## Windows scene launcher

Build `RVXShowcaseLauncher`, `RenderVerseSamplesCooked`,
`RVXGfx25CandidateCookedShadersDX12` and `RVXGfx25CandidateCookedShadersVulkan`
in the same build tree. Run `Samples/ShowcaseLauncher/Release/RVXShowcaseLauncher.exe`
under the Release tree. Each launch creates a separate sample process. Use
`--developer` to add lab cameras, real-scene benchmarks and validation.
Use `--self-test` to check the generated catalog and launch arguments.

The gallery reads `Showcases/ShowcaseCatalog.json` staged beside the launcher.
The sample host accepts `--showcase-profile realtime|cinematic` with High
Deferred. Existing CLI runs that omit this option keep the original quality
policy. For the first three scenes `--showcase-tour` animates a fixed bookmark.
For the gorge select `--view walkthrough`. The cinematic room requests RTGI
and uses ray-traced reflections at rest and SSR on the moving route.

Stage previews with Python 3.11+ and Pillow. Supply the four directories
produced by successful hero runs of `CaptureRealScenes.ps1`, each with an
explicit showcase profile, Deferred and no probes. This verifies hashes,
presentation and native diagnostics and writes lossless PNGs together with
their source identities to `RealScene/Previews` inside the destination tree.
Keep the original launch records next to the reports. Shader and room
overrides, alternate batching and temporal windows belong in the lab.
The preview stager rejects these runs even if the screenshot hash matches.

```powershell
$tree = 'build/win_x64_release'
$runs = 'bistro-hero','room-hero','northline-hero','gorge-hero' | ForEach-Object { "$tree/RealScene/Captures/$_" }
python -B Samples/RenderVerseSamples/Tools/stage_showcase_previews.py --build-dir $tree @runs
```

## Rainfall Gorge

The 256 m landscape uses 64 stitched patches with three LOD levels. Height,
bank geometry, lighting, wind and the stream share
`Samples/RenderVerseSamples/Showcases/RainfallGorge/Scene.json`. Reconfigure
and rebuild the sample when this layout changes, then stage the package.
The valley, stream and camera route are authored for RenderVerseX. The
trees, ferns, grass, fallen wood, rocks and sky come from
[Poly Haven Pine Forest](https://polyhaven.com/collections/pine_forest)
under [CC0](https://polyhaven.com/license). Additional cliff geometry and
surface maps are pinned in `Scripts/Assets/rainfall_gorge_geology.json`.
Keep the original
[ZIP](https://dl.polyhaven.org/file/ph-assets/Scenes/pine_forest.zip)
locally. Its SHA-256 is `9d08c4883a0b0eac2bd001ef874795d5120889b59e97c52f482cf1da77e42c33`.
The generator also verifies its size and SHA-1. Extract only
`polyhaven_pine_fir_forest.blend` for the Blender geometry step. The ZIP is
read directly for texture inputs. Use Blender 5.1, Python with NumPy and
Pillow, and the Release cooker. Acquire the locked scans once with
`python -B Scripts/Assets/fetch_rainfall_gorge_geology.py --output build/PineForest/Geology`.
All steps below work offline. The runtime only reads cooked resources.

```powershell
$src = 'build/PineForest'
$offline = '--background','--factory-startup','--disable-autoexec','--offline-mode',"$src/polyhaven_pine_fir_forest.blend",'--python-exit-code','1'
blender @offline --python Scripts/Assets/extract_pine_forest.py -- --canopy twig-clusters --archive "$src/pine_forest.zip" --output "$src/trees.npz"
blender @offline --python Scripts/Assets/extract_pine_forest_details.py -- --archive "$src/pine_forest.zip" --output "$src/details.npz"
python -B Scripts/Assets/bake_gorge_canopy_lod.py --trees "$src/trees.npz" --archive "$src/pine_forest.zip" --output "$src/far.npz"
python -B Scripts/Assets/fetch_rainfall_gorge_geology.py --verify-only --output "$src/Geology"
$inputs = '--pine-forest-archive',"$src/pine_forest.zip",'--pine-forest-trees',"$src/trees.npz",'--pine-forest-details',"$src/details.npz",'--pine-forest-distant',"$src/far.npz",'--geology-root',"$src/Geology",'--near-canopy-layout','crossed'
python -B Samples/RenderVerseSamples/Tools/stage_rainfall_gorge.py --build-dir build/win_x64_release --config Release @inputs
python -B Samples/RenderVerseSamples/Tools/stage_rainfall_gorge.py --build-dir build/win_x64_debug --config Debug --cook build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe @inputs
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId gorge-hero -Scenes rainfall-gorge -View hero -CaptureTick 24 -Backend vulkan -ShowcaseProfile cinematic -Pipelines deferred -BuildDir build/win_x64_release -Configuration Release -Preset win_x64_release
```

The offline stager requires RVXCook and RVXSampleCookedCatalogWriter. It
records input digests and credits in the package. The release marker
`.rvx-rainfall-gorge-ready` and `Nature/material-sources.json` must agree on
the near and distant tree digests. The distant canopy is placed in remote
groves, avoiding a switch of tree silhouette as a camera moves. Omitting
all scan arguments selects the procedural fixture. A fixture render cannot
qualify the scanned forest. Never replace a Golden with a gallery thumbnail.

Both profiles now use height fog and sample the opaque color and depth
snapshots for confirmed near-bank reflections. Realtime follows at most
12 steps and fades the hit between 11 and 16 metres. Cinematic uses 28
steps with a 22 to 38 metre fade. Offscreen or submerged hits retain the
prefiltered sky. Camera motion and wind use the previous presented state.
The TAA resolve writes reconstructed radiance into history. Only the
display output receives the neighbourhood-bounded sharpening operation.

The showcase recipe uses `--near-canopy-layout crossed` to keep both
depth layers of two orthogonal twig projections on the near trees.
For a reference capture, explicitly select `layered`, the cooker's
backwards-compatible default with all four directions. Both use the same
source coordinates, bend weights, materials and independently placed
distant groves. The chosen layout must match in the publication marker
and the material provenance. Compare the hero, forest, shore and vista
views and a moving sequence before promoting an alternative package.
The scene requires per-object wind bindings in both profiles. On static
bookmarks the capture verifies the recorded object velocity pass and a
positive count of masked rigid draws whose indexed vertices contain a
valid wind marker and positive bend weight. Use a sequence to inspect
motion. These counts alone cannot measure displacement or pixel coverage.

## Consecutive frames and street windows

Use a new run ID for each capture. The example records the nine requested
ticks ending at tick 24, after the host has finished loading the scene.
The final frame retains the usual capture name. The other P6 files and
the window manifest sit beside it. Install NumPy and Pillow in the Python
environment used for offline analysis.

```powershell
$tree = 'build/win_x64_release'
$tools = 'Samples/RenderVerseSamples/Tools'
& "$tools/CaptureRealScenes.ps1" -BuildDir $tree -Preset win_x64_release -Configuration Release -RunId glass-street-01 -Backend dx12 -Scenes bistro-showcase -ShowcaseProfile realtime -Pipelines deferred -View street -CaptureTick 24 -CaptureWindow 9
$run = "$tree/RealScene/Captures/glass-street-01"
python -B "$tools/analyze_temporal_window.py" $run --output "$run/window-metrics.json"
```

`-CaptureWindow` accepts 2 through 32 at 2560 by 1440. Each row records
the corresponding presentation, jitter, history, opaque and transparent
draw counts and readback digest. The analyzer accepts stationary camera
views only. It counts pixels that exceed a given display-luma change at
least once between adjacent frames. A smaller count is useful evidence
for the same input sequence. Check the crops and object order as well.
The object ID hash covers a complete single-draw Direct sequence within
one process. A missing hash means the sequence was unavailable.

For the room GI history diagnostic, select the stationary Cinematic hero,
Deferred High Direct and an explicit DX12 or Vulkan backend. Use
`-RoomGI -RoomGIView history -CaptureWindow 8` without SSR or an instancing
override. Vulkan requires its own clean native validation report and a
matching diffuse GI owner on every frame. See the
[history tests](../../Tests/RenderQuality/Delivery/test_history_parity.py).

For the moving control, give the capture a separate run ID and add
`-ShowcaseTour`. Inspect the actual frames and the `stationaryRasterCoverage`
flag. Active camera motion, deforming surfaces and discontinuities must
keep the regular temporal rejection rules. A zero-thickness pane whose
two candidate refraction samples are occluded blends the reflected surface
over the current framebuffer. Thick media retain their absorption path.

## Quality and performance

### Shading and submission

`--pipeline` selects the lighting recipe. The gallery uses Deferred High
for opaque geometry, followed by forward-only surfaces and translucency.
Realtime studies can also request Forward+. `--render-path` independently
selects how eligible pass work is submitted. Depth and opaque may use
GPU culling and indirect commands. Shadow and transparent draws retain
their own submission and ordering rules. A light count alone cannot
determine a submission route.

Build the cooked host, the backend shader catalog, `ImageContentValidation`
and `VisualGoldenValidation`. Run a matched submission pair with
`CompareDrawSubmission.ps1` before comparing speed.

```powershell
$tools = 'Samples/RenderVerseSamples/Tools'
& "$tools/CompareDrawSubmission.ps1" -RunId bistro-deferred-a -Backend dx12
& "$tools/CompareDrawSubmission.ps1" -RunId bistro-forward-a -Backend dx12 -Pipeline forward-plus
```

The defaults use the real Bistro assets, Release, Realtime, the hero
camera and tick 24. Northline and the authored room use tick 120. Select
them with `-Scenes roadside-station` or `-Scenes authored-living-room`.
Rainfall Gorge currently requires per-object wind and velocity bindings.
For an individual Realtime capture, use `-RenderPath gpu-driven` in
`CaptureRealScenes.ps1` and supply the same scene, camera and pipeline.

An indirect command can read the actual draw count from GPU memory.
The number of submitted batches, the number of input packets and the
executed draw count are separate quantities. An unavailable draw count
must remain unknown. Do not turn it into a zero or use the upper bound
as a measured count. Verify the exact AO field and shadow atlas on
the consuming lighting path in addition to command submission.

### Timing

During DX12 development pass `-Backend dx12` to both scripts. Compare
matching presented captures on both APIs for the cross-backend gate.
Use the same seed, profile, camera, tick, exposure, resolution and cooked
inputs. Keep Direct as the reference. The Release command below runs four
alternating DX12/Vulkan pairs on the selected scene at native 2560 by 1440.
It excludes 60 warm-up frames and measures 300 consecutive frames per run.

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId room-release-01 -Scenes authored-living-room
```

Inspect `ShowcasePerformance/<run-id>/summary.json` and each raw frame series.
Present-return intervals include host waits. GPU timestamps measure graphics
work separately. A realtime run needs both 60 mean FPS and P95 intervals at
or below 16.67 ms. A timing miss keeps the remaining pairs running. Missing
evidence aborts the series. Use `-Motion` for the opening 360 ticks of a tour.
The [delivery matrix](../../Tests/RenderQuality/Delivery/matrix.py) applies
the hard realtime gate to Windows DX12. The measurement script still records
all misses on Vulkan for comparison. Run each backend separately. Check
every round using the sum of integer nanoseconds and the nearest-rank P95.
For 300 intervals, the sum must be at most 5,000,000,000 ns and the 285th
sorted interval at most 16,670,000 ns. New reports include
`totalPresentIntervalNs` and `p95PresentIntervalNs` in each timing record.
Replays of older reports recover both values from the frame series.

Use `-BorderlessWindow` consistently across a comparison if desktop borders
would interfere. Minimized or zero-sized surfaces invalidate a run.
Do not combine diagnostic and qualification results. `-TraceSetup` runs one
pair with additional CPU scopes and RHI creation counters. The scopes
overlap and include children. Device-local usage is a driver sample every
30 measured frames when available. Host wait time and frame preparation
can overlap render-thread work. Loading is excluded from frame statistics.

`-DeferredInstancing` explicitly selects the ordered Deferred Direct
experiment in both scripts. This path groups adjacent compatible visible
draws in their original order. The physical stream must contain the exact
submitted members. Both scripts require a real draw reduction, full packet
coverage and zero batch fallbacks on every measured or captured frame.
Keep the default Direct run as the control, and check pixel equality
before timing. Rainfall Gorge uses per-object wind bindings and is excluded.

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId room-trace-01 -Scenes authored-living-room -TraceSetup
```

Performance experiments follow image verification. First isolate frame
preparation, graph recording, GPU time and synchronization. For geometry-bound
views, test a Nanite-style hierarchy of mesh clusters with offline geometric
error, seam constraints, GPU visibility and residency counters against Direct.
For indirect lighting, evaluate a Lumen-style surface cache with screen
traces and off-screen ray queries against the room's static RTGI reference.
Compare window and floor errors separately at seeds 2603, 9457, 17389 and
42131, then test disocclusion and camera cuts. These are future experiments.
Auto requires equivalent images and repeatable gains before changing policy.

## Amazon Lumberyard Bistro

`bistro-showcase` uses the Amazon Lumberyard Bistro scene (Amazon Lumberyard,
NVIDIA ORCA, CC BY 4.0). The pinned NVIDIA RTXGI glTF supplies the street and
restaurant interiors. A low sun and three shadow-casting pendants light the
restaurant. Fourteen short-range lights follow the terrace, menus, threshold,
sconces and bar. All views share the same environment and exposure.
The `hero` camera frames the scooter and the corner entrance.
`street` preserves the original RTXGI position and field of view. `overview`
and `interior` retain the wide and dining room cameras. Use tick 24 for
framing and tick 120 for longer comparisons. Ticks 420 and 620 cover
the last two camera keys of the Bistro tour. For a moving comparison use
`-ShowcaseTour -View hero -CaptureWindow 9 -CaptureTick 620`. Repeat with
`RVX_SHOWCASE_PREPARE_AHEAD=1` in the child process to exercise overlapped
preparation before entering the capture window. The visual contract still
checks each presented frame inside the window.

After a manifest change an existing Release package can be republished with
`python -B Samples/RenderVerseSamples/Tools/stage_bistro.py --refresh-manifest --build-dir build/win_x64_release --config Release`.
The tool verifies the original marker, catalog and cooked files first.
It retains the previous package and leaves the model and texture bytes intact.

From the repository root, with Python, NumPy, Pillow and a staged
`CourtyardCooked` environment:

```powershell
python -B Scripts/Assets/fetch_bistro.py --output build/BistroStudy/acquisition-nvidia
python -B Scripts/Assets/fetch_bistro_adapt.py --acquisition build/BistroStudy/acquisition-nvidia --output build/BistroStudy/source-bistro-r2 --max-texture-size 1024
python -B Samples/RenderVerseSamples/Tools/stage_bistro.py --source build/BistroStudy/source-bistro-r2 --build-dir build/win_x64_debug --cook build/win_x64_shipping_host_release/Source/Programs/RVXCook/Release/RVXCook.exe
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId bistro-local-01 -Scenes bistro-showcase -Pipelines deferred -View hero
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId bistro-interior-01 -Scenes bistro-showcase -Pipelines deferred -View interior -CaptureTick 24
```

The Debug host shares a single deadline across loading, pre-roll and all
fixed frames. The capture wrapper allows 1,200 seconds for Bistro by default.
Use `-ReadyTimeoutMs` to override it. Each launch record includes the budget
and full process duration, including startup and shutdown.

The adaptation converts DDS and specular/glossiness materials, limits texture
resolution for this profile, and repairs invalid tangents. Inspect the generated
adaptation report when comparing with another renderer. The source and cooked
packages carry the attribution and modification notice. See the [original
asset](https://developer.nvidia.com/orca/amazon-lumberyard-bistro) and the
[RTXGI scene description](https://github.com/NVIDIA-RTX/RTXGI-Assets/blob/6c3caa658d419a00866fcf6b387b0140c1950e17/Bistro.scene.json).

## Northline roadside station

The default `hero` view frames the car under the warm key and cool rim lights.
Use `bay` for a higher angle or `detail` for a front-quarter close-up. The
inspection lights are on for static views. With `--view play`, start in the
forecourt, walk under the canopy into the glass office, then enter the
inspection bay through the side doorway. Approach the electrical control on
the shared wall and press E to switch the inspection lights. WASD moves,
the arrow keys turn the camera. Walk back out through the office to the forecourt.

From a configured Windows Debug build with the workshop assets already staged:

```powershell
python -B Samples/RenderVerseSamples/Tools/stage_roadside_station.py --build-dir build/win_x64_debug
$bin = 'build/win_x64_debug/Samples/RenderVerseSamples/Debug'
$shaders = (Resolve-Path 'build/win_x64_debug/Tests/Fixtures/Gfx25CandidateShaders/DX12').Path
& "$bin/RenderVerseSamplesCooked.exe" --sample roadside-station --view play --backend dx12 --pipeline deferred --quality high --render-path direct --cooked-shader-root $shaders
```

The `walkthrough` camera follows the same movement and switch logic as manual
play. Use `CaptureRealScenes.ps1` with a new run ID, `-Scenes roadside-station
-View walkthrough -Pipelines deferred`, and `-CaptureTick` 360, 480 or 900.
The default walkthrough checkpoint is 480 with a 1,200-second timeout.
The three checkpoints show the bay lights off, the same view with the lights
on, and the return to the forecourt. Wet asphalt and puddles are authored surfaces.

`RoadsideStationCooked` retains the licensed vehicle, environment and six props
from the workshop. The B03 workbench and station building are generated locally.

## Shared asset packages

The old courtyard car and standalone workshop entries are retired. Keep the
intermediate assets. `CMake/StageCourtyardAssets.cmake` stages `CourtyardCooked`
with the environment used by Bistro and the car used by Northline.
`CMake/PublishWorkshopScene.cmake` assembles `WorkshopCooked` from the
courtyard assets and the licensed prop packages. The station staging script
checks that input catalog, retains the eight shared assets and builds its
own architecture and bench. Both CMake scripts require a new build-local
output path under an existing parent.

Initial source assets: Poly Haven `tool_cart`, `metal_tool_chest`, `old_tyre`,
`industrial_wall_lamp`, `Shelf_01`, and `metal_toolbox`, glTF with 2K textures.
Acquisition: `Scripts/Assets/fetch_polyhaven_workshop.ps1` (PowerShell 7).
Sources stay under ignored `assets/models/polyhaven-workshop`; no automatic
large-file commit or CI qualification promotion. The download plan has a
128 MiB cap, checks provider MD5 and records local SHA256. Existing bytes with
different hashes are never silently replaced. Source bytes are never executed.

After acquisition, run `python Scripts/Assets/generate_workshop_catalog.py
--root assets/models/polyhaven-workshop`. This verifies the SHA256 inventory,
static triangle geometry contract, material extension set and external glTF
dependency closure before creating a v4 source catalog. Unsupported content
fails rather than being silently dropped. `SampleCookedCatalogWriter` accepts
`--source-catalog` with `--derived-from` to preserve that entry's license,
author and policy; it stages the actual license into the hashed cooked package.

Powered by Poly Haven: https://polyhaven.com/ . Assets are CC0; provenance is
retained despite attribution not being required for downloaded CC0 assets.
License: https://polyhaven.com/license . API terms:
https://github.com/Poly-Haven/Public-API/blob/master/ToS.md .
The Porsche retains its separate CC-BY-4.0 attribution.

## Complete authored interior

`authored-living-room` loads The Grey & White Room by Wig42 (CC-BY-3.0),
using the glTF research-scene adaptation pinned to
`2b9fc945d7016048fe7099d67de9024241714ff3`. Original geometry, hierarchy,
camera and environment transform are preserved. Source downloads and cooked
outputs remain local; source license and hashes travel with the cooked catalog.
The source is documented at https://benedikt-bitterli.me/resources/ and
https://github.com/ErfanMo77/gltf-research-scenes/tree/main/scenes/living-room .

The original environment is PBRT equal-area, reprojected to the engine's
equirectangular convention by `Scripts/Assets/prepare_grey_white_room.py`.
This raster evaluation uses IBL, GTAO, SSR and TAA. The room has no authored
punctual lights. The original raster path and the Forward+ control sample
global IBL. Realtime Deferred reads a local irradiance field in the new
five-texture V3 environment. Cinematic keeps the ray-traced transport path.
Both showcase profiles use the same manual camera setting of EV100 1.
Legacy CLI runs keep their original exposure.

### Bake and compare the local field

Use the verified local acquisition and converted environment from
`assets/models/grey-white-room`. The Blender CPU bake consumes the original
geometry, embedded textures and transformed PFM as one verified set. It
traces sky visibility and diffuse bounces at a 15 × 9 × 11 grid. The lowest
layer fits under the sofa. Each valid probe stores six directional
irradiances plus first and second distance moments. Straight-through glass
is an approximation. The bake excludes specular paths and dynamic changes.

```powershell
$tree = 'build/win_x64_release'
$field = "$tree/living-room.rvxprobes"
blender --background --factory-startup --disable-autoexec --offline-mode -t 1 --python-exit-code 1 -P Scripts/Assets/bake_room_irradiance.py -- --output $field --samples 4096 --bounces 2
python -B Tests/RenderQuality/test_room_irradiance.py -v
python -B Samples/RenderVerseSamples/Tools/stage_living_room.py --build-dir $tree --config Release --volume $field
$capture = 'Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1'
$settings = @{Scenes='authored-living-room'; Pipelines='deferred'; Backend='dx12'; View='hero'; CaptureTick=120; BuildDir=$tree; Configuration='Release'; Preset='win_x64_release'; ShowcaseProfile='realtime'}
& $capture @settings -RunId room-volume-01
& $capture @settings -RunId room-sky-control-01 -RoomGlobalIBL
```

The stager verifies the paired bake JSON, reprojects the original sky for
a byte comparison, and cooks the extra texture through
`environment.localIrradiance`. Its relative path, byte count and digest
are bound to the cook manifest. The runtime reads the V3 product only.
Unmodified four-texture V2 products remain readable. A V2 realtime room
reports the missing field and cannot qualify as a local-lighting capture.

The paired runs keep the same host, catalog, exposure, seed and tick. Inspect
`renderDiagnostics.localIrradiance`. The local run requires the exact
executed and presented frame number. The explicit `--room-global-ibl`
control requires global IBL execution with both local frame numbers zero.
The field replaces the diffuse sky estimate at covered pixels. A directional
distance bound reduces the sky term on occluded specular rays. An actual SSR
hit can then replace the selected material lobe. The room source reference
remains independent of engine screenshots.

Diffuse environment assets store irradiance, not irradiance divided by pi.
Both raster consumers apply Lambert reflectance/pi exactly once. The physical
convention is described in Filament's diffuse BRDF integration:
https://google.github.io/filament/main/filament.html . Exposure is kept explicit;
changing EV to compensate for a missing BRDF normalization is not a valid fix.

## Repeatable local comparison

The repository reference is Tungsten's `source/TungstenRender.png`, pinned and
SHA-256 checked by `Tools/FetchRoomReference.ps1`. It is an external visual
target, not an engine Golden. Tungsten -> PBRT -> glTF material conversion is
approximate (notably leaf transmission); identical geometry/camera alone does
not imply pixel equivalence.

Reference convergence first addresses proven defects: explicitly High-cooked
environment data, and independent selected-lobe reflection guides for coated
surfaces. Both material lobes remain in HDR; single-ray SSR replaces only the
selected lobe, retaining the other layer's IBL. It does not overwrite base
GBuffer roughness. The local field gives the raster path a low-frequency
estimate of occluded lighting. Offscreen mirror reflections still require
an additional source of directional radiance.

Rough SSR receivers additionally use bounded, confidence-normalized spatial
denoising (at most 7x7 trace texels), guided by selected lobe, roughness, normal
and depth. Smooth full-resolution reflections retain their exact sample;
smooth half-resolution reflections retain bilinear reconstruction. No-hit
neighborhoods remain misses. This reduces single-ray/half-resolution noise;
it is not a GGX cone integral and does not create offscreen reflection data.

After building the host and `RVXGfx25CandidateCookedShadersDX12`, run:

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId <unique-id>
```

This preserves the original three-scene default at 2560x1440, High, Direct, fixed tick
120 through Forward+ and Deferred. It records the actual executable/shader
hashes, reports, native diagnostics and images under a new build-local evidence
directory; nothing is overwritten or promoted to a Golden. `-Probe exposure`
adds GPU exposure readback. `-Probe ao` is a separate moving-camera experiment,
not a fixed-camera beauty comparison: the host deliberately moves the camera
to verify AO history reprojection. Functional execution and clean native
diagnostics do not constitute visual approval or performance qualification.

For static views the script checks the actual local shadow atlas and draw
counts as well as the selected camera. Bistro requires three shadowed spots
and fourteen point lights. Northline requires two shadowed spots and its
inspection switch on. Keep the room free of additional fixtures when
comparing its light transport.

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId northline-01 -Scenes roadside-station -Pipelines deferred -View hero
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId northline-detail-01 -Scenes roadside-station -Pipelines deferred -View detail
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId room-gi-01 -Scenes authored-living-room -Pipelines deferred -RoomGI -RoomExposureEV100 1 -RoomGISeed 2603
```
