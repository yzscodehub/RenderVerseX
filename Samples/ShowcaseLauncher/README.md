# RenderVerseX Scene Gallery

Build `RVXShowcaseLauncher` and `RenderVerseSamplesCooked` for the same Windows
configuration. Stage each scene package and cook the shader catalog for the
selected backend. Open `build/<preset>/Samples/ShowcaseLauncher/<configuration>/RVXShowcaseLauncher.exe`.

The gallery opens directly on Bistro at Dusk, Grey & White Room, Northline
Automotive and Rainfall Gorge. Choose a camera, Realtime or Cinematic profile,
backend and resolution. All four default to Direct submission and Deferred High.
Each launch saves its command, host log and reports under
`RealScene/LauncherRuns` in the build tree.

## Experimental Scene GI

On the four Showcase scenes, choose **Realtime + Scene GI** or
**Cinematic + Scene GI** in **Profile**. The original Realtime and Cinematic
profiles are unchanged. Realtime remains the startup choice.
The gallery preview stays the same when you change profiles. Select
**Launch scene** to see the chosen lighting in the running scene.

| Profile | Additional host arguments | Lighting |
| --- | --- | --- |
| Realtime + Scene GI | `--scene-gi diffuse --scene-gi-samples 1` | Full-density diffuse GI with the scene's usual screen-space reflection settings |
| Cinematic + Scene GI | `--scene-gi lit --scene-gi-samples 2` | Full-density GI with lit reflections and SSR disabled |

Both choices require hardware ray tracing on DirectX 12 or Vulkan, the
matching cooked shaders, and High quality with Deferred / Direct. In developer
mode, choose Deferred / Direct first. Other routes hide the Scene GI choices.
While Scene GI is selected, the route stays locked. Switch to the original
Realtime profile to compare submission routes. The launcher does not retry
with different lighting if the requested path fails.

These are interactive sessions. Camera bookmarks and tours use the usual
controls. The host enables Scene GI after scene readiness and validates its
first live presentation. The launcher records the request in `command.txt`.
Check `host.log` and `sample.json` for the outcome. A live run does not
certify image quality or performance. The four-scene suite has yet to meet
its native 2560 × 1440 realtime target of 60 FPS and a P95 presentation
interval of at most 16.67 ms. The Benchmark and Rendering Lab tabs retain their
original settings, including the separate room GI experiment.

## Developer tools

Start with `--developer` to add three tabs. On **Showcase** and **Benchmark**,
select **DirectX 12** with **Realtime** to choose **Pipeline / Submission**.

| Scene | Available combinations |
| --- | --- |
| Bistro at Dusk | Deferred / Direct, Deferred / GPU Driven, Forward+ / Direct, Forward+ / GPU Driven |
| Northline Automotive | Deferred / Direct, Deferred / GPU Driven, Forward+ / Direct, Forward+ / GPU Driven |
| Grey & White Room | Deferred / Direct, Deferred / GPU Driven, Forward+ / Direct, Forward+ / GPU Driven |
| Rainfall Gorge | Deferred / Direct |

Changing the scene, profile or backend resets the selection to Deferred /
Direct. Cinematic and Vulkan keep that route. The gallery records the exact
pipeline and submission arguments in `command.txt`. For GPU Driven launches,
the gallery checks `requestedRenderPath` and `actualRenderPath` in
`sample.json` before confirming execution. It never retries with Direct.

- **Rendering Lab** opens a fixed camera on a full scene. Inspect Northline
  clearcoat in Detail, Bistro glass in Street, Bistro lighting in Interior,
  and Gorge water in Shore or Cascade. These routes use Realtime. Reflection
  & GI uses the original room GI experiment at Hero, EV 1 and seed 2603.
- **Benchmark** runs one selected route at its Hero camera in Realtime High,
  2560 × 1440. The host warms up for 60 frames and measures the next 300.
  The launcher shows FPS from the mean interval between presentation returns,
  the P95 of those intervals, mean accepted CPU render time and GPU terminal
  critical path P95. Both P95 values use nearest rank. A failed assessment,
  incomplete timing, mixed route or tier fallback invalidates the run.
  **Open results** includes `sample.json`, `assessment.json` and
  `benchmark-frames.json` for a successful run.
- **Validation** keeps Render Quality Lab, Scene Lifecycle, Physics Sandbox
  and Character Animation. Build the development `RenderVerseSamples` host
  for the last three fixtures. The original sample IDs remain available to
  automation outside the gallery.

Lab and benchmark entries reuse the source showcase's local preview and
cooked package. The preview identifies the scene. The selected bookmark
determines the camera at launch.

## Catalog and checks

The build uses Python 3.8+ and its standard library to run
`Scripts/stage_showcase_catalog.py`. The generated `ShowcaseCatalog.json`
sits beside the executable. No Python installation is needed at runtime.
CMake tracks the generator and both inputs under `Samples/RenderVerseSamples`.

- `Showcases/ShowcaseCatalog.json` defines labels, groups and camera choices.
  A gallery alias selects a registered sample through its `sample` field.
- `Manifests/renderverse-samples.json` supplies the default pipeline, quality
  and available bookmarks. A catalog pipeline assertion must match it.

Run `RVXShowcaseLauncher.exe --self-test` to check visibility, launch
arguments for both Scene GI profiles on both backends, invalid combinations,
benchmark summaries, invalid timing and submission evidence,
and Windows command-line quoting without opening a scene. The
in-memory catalog regression runs from the repository root with
`python -B -m unittest discover -s Tests/RenderQuality -p test_showcase_catalog.py`.
