# RenderVerseSamples

Open `RVXShowcaseLauncher` to explore the four real scenes. The launcher
starts the cooked host for gallery, lab and benchmark runs. The development
host `RenderVerseSamples` keeps regression fixtures available to existing
automation. Both hosts use the same engine, world, capture and reporting
lifecycle. Each sample ID selects an independent scene controller.

Samples create scene meaning and set backend-neutral engine policy. They do not
record RHI commands, construct backend objects, schedule private RenderGraph
passes, or maintain separate Direct and GPU-driven scene paths.

## Real scenes

Use [the cooked scene guide](REAL_SCENE_SHOWCASES.md) to stage and capture
the four presentations. Launch `RVXShowcaseLauncher` or start
`RenderVerseSamplesCooked` with `--showcase-profile realtime` or
`--showcase-profile cinematic`. Both use the `hero` bookmark by default.

On Windows, fixed-length runs, screenshots and benchmarks initially appear
behind other applications. The [background presentation checks](../../ArchitectureReview/BackgroundWindows.md)
exercise native swap chains and framebuffer readback. Interactive starts keep
the usual foreground behavior.

The [streaming preview](../../ArchitectureReview/LiveClusters.md) cooks fresh
page files and runs an isolated DX12 Gorge comparison. The [room lighting
guide](../../ArchitectureReview/LayeredReflections.md) covers the opt-in
layered GI and SSR capture and the corrected living-room tour.
The [room comparison](../../ArchitectureReview/RoomFinish.html) includes the
measured 2K captures. When the room uses diffuse-only GI with SSR or layered
beauty output, a present local atlas now supplies indoor specular occlusion.
The full incident-lit reflection path and non-beauty diagnostics keep their
previous routing.

| Sample | Subject | Other views |
|---|---|---|
| `bistro-showcase` | Paris cafe at dusk, lit terrace and dining room | `street`, `overview`, `interior` |
| `authored-living-room` | Grey & White Room, original camera and environment | Optional Deferred `--room-gi` |
| `roadside-station` | Northline inspection bay, vehicle paint and local shadows | `bay`, `detail`, `play`, `walkthrough` |
| `rainfall-gorge` | Forest stream, wet banks and a small cascade | `shore`, `forest`, `cascade`, `vista`, `walkthrough` |

### Separate point-light GI history

The fixed 2K room experiment can accumulate the environment and point-light
bounce independently. Use the
[optional shader package and capture recipe](../../ArchitectureReview/G3Response.md)
with the cooked host. A regular shader package alone cannot run this mode.
The extra programs are loaded only on request.

- Add `--room-gi-layers` to a fixed `--room-gi-lights` capture with explicit
  `--room-gi-view history` or `--room-gi-view beauty`. The experiment uses
  Deferred High Direct, the static Hero camera, EV100 1, and DX12 or Vulkan.
- The point signal rejects history at a light jump. A proven stationary
  environment may retain its independent history. Check both identities in
  the capture report.
- In a layered `beauty` capture, add `--room-gi-ssr` for screen-space
  reflections. The [capture recipe and evidence](../../ArchitectureReview/LayeredReflections.md)
  cover both backends. The trace must execute on the presented GI frame.
  A jump still commits the point-light result while rejecting its old samples.
  The history diagnostic and benchmark remain separate.
- `--room-gi-samples` accepts 1, 2 or 4 only on this layered path. The
  default remains 4. The static timing recipe selects both lights and the
  history view with a 180-interval benchmark and no capture or validation.
  See [quality and performance measurements](../../ArchitectureReview/G3Cost.md).

## Scene comparisons

Run scene tests, screenshots, and draw-submission comparisons at 2K
(2560×1440, 16:9) by default. The hosts accept explicit `--width` and
`--height` for size-specific tests. Use the declared extent when replaying
an existing fixed-size reference or smoke fixture.

```powershell
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CompareDrawSubmission.ps1 -RunId bistro-geometry-01
pwsh -NoProfile -File Samples/RenderVerseSamples/Tools/CompareDrawSubmission.ps1 -RunId northline-geometry-01 -Scenes roadside-station
```

The first command compares Direct and GPU-driven submissions using
the Bistro hero shot in Deferred High. Choose `-Pipeline forward-plus`
to compare submissions within Forward+. An image mismatch stops the
timed comparison for that scene. See the [scene guide](REAL_SCENE_SHOWCASES.md)
for prerequisites and the complete execution checks.

## Internal regression fixtures

`RenderVerseSamples --list` enumerates stable development IDs. Automation
uses these fixtures for controlled workloads and negative cases. For example,
the parameter grid checks known metallic and roughness combinations, while
the fixed instance set isolates culling and indirect command generation.

| Id | Purpose | Asset behavior |
|---|---|---|
| `model-rendering` | Minimal production model-to-scene rendering | Compatible catalog override |
| `model-viewer` | User model loading, bounds framing, orbit inspection, optional HDR/EXR environment | Catalog asset or `--model` |
| `pbr-materials` | 5x5x5 metallic/roughness/base-color parameter cube under texture IBL | PBR model plus required environment |
| `asset-gallery` | Static multi-model catalog gallery through the production resource path | Three hermetic defaults; `--asset`/`--model` focuses one item |
| `lighting-shadows` | Directional light and engine-owned cascaded shadow sampling | Fixed caster/receiver fixture |
| `render-pipeline` | Engine-owned shadow, scene, sky, bloom, and tone-mapping Pass chain | Fixed pipeline fixture |
| `rendering-stress` | Deterministic retained-scene/GPU-scene stress with fixed object churn profile | `r7-triangle` plus PR workload (`1k` objects, dirty `10`, churn `100`) |
| `gpu-driven` | Direct/GPU-driven parity over identical scene semantics | Select with `--render-path` |
| `particle-fire` | Cooked CPU billboard fire: HDR flipbook, additive blend, distortion, reactive mask, and one bounded light hint | Fixed package-only `.rvxvfx` |
| `particle-smoke` | Cooked CPU billboard smoke: premultiplied blend, required soft depth, and reactive mask | Fixed package-only `.rvxvfx` |

`asset-gallery` intentionally does not offer in-process model switching yet.
Per-run selection remains deterministic until scene destruction and Resource
unloading are qualified together; the report marks `RuntimeAssetSwitching` as
unsupported rather than hiding the limitation.

`pbr-materials` uses a true 5x5x5 validation layout: X varies metallic, Y
varies perceptual roughness, and Z selects five fixed base-color families. The
default factor cube and the optional `pbr-material-texture-cube` asset preserve
identical scene semantics while exercising factor-driven and texture-driven
metallic/roughness input in separate runs. Automation compares their captures
instead of consuming a material-parameter axis for implementation provenance.

## Asset contract

- `--asset <id>` resolves one catalog model.
- `--model <path>` loads exactly that user path and records user-supplied
  provenance; it never falls back to another model.
- `--environment <id>` resolves one catalog environment when the selected
  sample accepts environments.
- `--environment-file <path.hdr|path.exr>` loads exactly that environment.
- `--catalog <catalog.json>` and `--asset-root <directory>` select a strict
  catalog/root pair.
- Smoke runs accept only redistributable catalog assets with complete license
  and source metadata.
- Particle VFX scenarios accept only the runner-admitted Effect catalog id; at
  runtime they read the staged `.rvxvfx` package and its same-directory cooked
  atlas. They do not import, compile, or read authoring `.rvxparticle`/`.tga`
  inputs.

Catalog paths are normalized and required to stay under the selected asset
root. Missing entries, traversal, duplicate ids, incomplete provenance, and
missing files fail closed.

## Readiness and evidence

Finite automation can use bounded warm-up:

```text
RenderVerseSamples --sample pbr-materials --backend dx12 --smoke \
  --frames 1 --wait-ready --ready-timeout-ms 30000 \
  --ready-max-frames 64 --screenshot actual.ppm --report report.json
```

`--frames` is the minimum frame count when `--wait-ready` is present. The host
stops only after the sample-specific readiness contract is met, or fails after
the timeout/frame bound. A requested screenshot is captured on the next frame
after readiness so it represents the qualified state.

Reports distinguish requested policy from realized execution. GPU-driven
success requires a recorded GPU culling graph pass and an indirect submission;
Direct success requires a Direct execution report and no indirect submission.
DX12/Vulkan parity gates render the same `gpu-driven` scene twice and require
zero differing pixels. Metal registers the same gates when built on Apple.

The GFX17 fire/smoke 640×360 DX12/Vulkan Forward+/Deferred matrix is a
functional gate: it proves a presentation-aligned particle packet, atlas,
upload, draw, and effect-specific receipt. 1280×720 visual-quality/ROI
qualification is intentionally reserved for GFX24.

All product-facing samples are independent controllers under `Scenes/` and are
registered in `RegisterSamples.cpp`. Low-level backend and contract coverage
belongs in `Tests`; removed `Samples/Basic` and `Samples/Showcase` layouts must
not be restored.
