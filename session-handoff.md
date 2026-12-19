<!-- harness-handoff: gfx-24 -->

## Paused by user after Bistro motion acceptance, 2026-12-19

The requested Release-only DX12 CPU work is paused. Do not start another
experiment until the user resumes. This supersedes older priorities. Release 4F8CC475C148 on the RTX 4070 Ti
was tested at 2560x1440, Realtime, Deferred High, Direct, VSync off.
The prepared Hero tour achieved 74.65 FPS, worst trial P95 14.80 ms in ticks 61-360,
76.44 FPS, worst trial P95 15.36 ms on repeat and 73.46 FPS, worst trial P95 15.84 ms through the
final key at 620. All twelve trials passed. 33 of 4640 intervals exceeded
16.67 ms. The serial comparisons remain independent and preserve their misses.
Fixed Hero reached 70.68 FPS, worst trial P95 15.71 ms and Street 79.99 FPS, worst trial P95 14.95 ms.

- 29 historical native image samples and 18 later serial/overlap frames
  matched. The later windows also match C61EBECEE835. No Golden was edited.
  The manifest refresh preserved 852 cooked file digests. The source already
  contained Rainfall Gorge. Bistro now additionally declares ticks 420 and 620.
- Verified live input directions, frame/camera stamps, DPI-correct recovery
  from minimize and Auto/DX12 selection. The VSync A/D probe recorded
  70.43 FPS and 15.82 ms P95 across 400 consecutive
  intervals. The unbounded Auto tour presented 423
  changes of camera position after restore. Do not pool these with the bench.
- Measurement commands and immutable receipt identities are recorded under
  gfx-24. Read Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md and
  build/RenderQuality1212/tourcpu-m-final.json plus the comparison, full-comparison
  and worker-study files. Use new RunIds and serialize GPU and build commands.
  Normal Motion remains the serial control. Add -PrepareAhead for the
  overlap comparison and -MotionEndTick 620 for the longer window.
- Release Architecture 17e968e5aa354c8aba2e222515393f19 and Build Truth 68e7d8dbb81545388bc3176d8e8f794a
  share source 184dee6380b4. No new Debug, Shipping or Vulkan
  qualification. Keep Auto submission policy unchanged. gfx-24 remains active
  for the wider render-quality program.

On resumption, start from the slow frames recorded in tourcpu-m-final.json.
The full roadmap remains open for the other scenes, profiles and backends.

## Local checkpoint, 2026-12-19

The integrated renderer is at 15add433e074 and the separate architecture
review at 61a2c427040d. Release Architecture passed on the latter in an
isolated LF checkout. See local-milestone-architecture in feature_list.json.
The DX12 results and Build Truth above predate these commits. No new GPU
run was performed. The pause and next step above still apply.

## Live Bistro startup fix

The user saw the default camera under a wall after the first preview.
The initial non-qualifying run loaded the model but never confirmed
environment presentation and remained at 175 visible objects. The old
camera and all input waited for that confirmation. Release 651CAA3DDE18
applies the live bookmark before the first Tick, accepts navigation while
loading and gives the renderer bounded time to acquire publications.
The finite DX12 Hero readback matches E9C1F54838BA. Both live probes
reached readiness. See build/RenderQuality1212/bistro-view2-*.json.
Their final views differ, so do not compare their FPS as a matched pair.
In the live user window, samples 61-1200 had continuous native intervals
with zero replacements. This is not a controlled benchmark. The actual
window showed the street and the cafe in two observations. No further
camera reset or interaction was injected. Work was paused at that checkpoint.

## Earlier Bistro interactive preview

Release host 64E2C733FC adds live mouse drag, wheel, pan, WASD, Q/E, Shift
and bookmark reset using R. Only unbounded, non-automated Bistro views
can navigate. The DX12 2K Hero capture matched the earlier timed host.
The user subsequently resumed the CPU work. The earlier benchmark below used E9C1F54838BA.

## December 19 Release checkpoint requested by user

Paused after the Bistro CPU step. No follow-up optimization has been
started. Keep gfx-24 active. The timed Release host was
E9C1F54838BA. See Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md,
build/RenderQuality1212/street60-10-comparison.json and the four-run
ShowcasePerformance/street60-10-tour-bench/summary.json under
build/win_x64_release. Preserve the failed timings from earlier candidates,
including C2294846C37C where both host and renderer timing changed abruptly.
Do not attribute that variation to a specific scheduler setting without
a controlled comparison. No CPU set or QoS override remains.

The DX12 realtime native 1440p Deferred Direct Street view passed all
four runs. The default Hero view missed P95 in three of four runs and
the deterministic Hero tour missed all four. This does not qualify the
whole scene. The 20 matched image hashes include both raster pipelines
and stationary and moving nine-frame windows. Keep Auto, image quality,
shader inputs and the Golden set unchanged. The new default virtual
gateway method requires recompiling existing binary clients.

On user resumption, first inspect the current tree and maintain the same
Release preset. Review the measured moving-camera view plan, graph setup
and recording costs and the Hero slow frames. Compare the same moving
ticks including previous transforms, visibility, shadow and transparent
ordering, descriptor retirement and presented frame evidence. Do not use
the static plan when camera-dependent depth or order changed. Work on
other backends and the full Debug and Shipping gates remains separate.

## Earlier December 19 Bistro CPU and image parity checkpoint

Use Release first for iterative DX12 performance. The earlier host was
471594550E4F. The CPU study and settings are documented in
Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md. See
build/RenderQuality1212/bs12-comparison-retry.json and worker-bs11.json.
Twenty matched 2K Direct images, both GPU-driven route readbacks and
three other gallery images passed. No Auto, Golden or shader change.
Do not reuse the interrupted bs11-c-bench or bs11-c-trace. Full repeats
are bs11-c-bench-retry and bs11-c-trace-retry. Timing failures remain
in the ledger. All three integrated receipts share a372c8ac6be7.

The 31.70 FPS mean and 42.43 ms P95 still miss the realtime budget.
Prioritize remaining graph setup, shadows, translucency and GBuffer
recording cost. Use explicit Direct and equal input coverage. Test
static, motion, release-pending and newly visible frames before timing.
Retain explicit -TraceWorker default and normal for scheduling comparisons.
Other platform/profile policy remains unchanged. The prior static draw
validation, submesh and batch work below is now implemented and tested.
Complete current Vulkan and full gallery qualification separately.

## December 13 DX12 scheduling checkpoint

M3 quality and M2 CPU work remain active alongside M7 measurement. The
four-scene launcher and nature runtime are usable. The current shader cook
matched all 139 tested DXIL payloads. Four-pair GPU results are archived in
build/RenderQuality1212/timing7-{gi,ssr}-comparison.json and the two
ao3-*-comparison.json files.

Scheduling probes ran serially with the worker observation build. See
build/RenderQuality1212/worker-gorge1.json for four balanced pairs. Keep
normal priority experimental. In worker-bistro1-4-default the reported GPU
scene allocation doubled. The comparator rejected this series. The fourth
default sample retained two GPU scene buffer sets, all seven others one.
The terminal frame upload was zero in all eight. Capture capacity and
in-flight status at allocation before repeating a full alternating series. The
static draw-plan proof and rigid depth/shadow batch follow-ups are still
pending. The requested Astra agents hit their usage limit before those
changes. Recheck timing and queue diagnostics in Debug and native lanes.
Refresh Build Truth and Shipping on the integrated product before any
final qualification claim.

## December 12 rendering paths and GPU diagnostics

The user asks us to choose, implement and measure techniques based on the
actual bottleneck. Keep the original M0-M7 plan. The current decisions and
commands are in Samples/RenderVerseSamples/RENDER_PERFORMANCE.zh-CN.md.
The visible gallery uses four real scenes. Diagnostic fixtures remain
internal. Use DX12 first. Keep Auto, the reference Direct path, and approved
Goldens unchanged.

F23907A1B captured all eight matched attribution studies under
build/RenderQuality1212/attribution03-*.json. Their CPU setup and GPU
GraphicsOnly runs use separate queues and windows. The four seeded room
images matched after the transport change, including all ray totals. Static
and moving Bistro windows matched for nine frames each. One later GI
repetition failed strict timing containment. TimingStaleObserverRepro.xml
reproduced the late callback. TimingStaleObserverFixed.xml confirms the
per-recording guard. Preserve negative cases. Recheck the Release and
Debug targets, repeat the paired timing study with the new observer, and
then run fresh architecture, native, Build Truth and Shipping evidence on
the integrated source. The two offline shader roots for this comparison are
build/RenderQuality1212/experiments/{anchor-dx12,filter-transport-1}.

## Earlier December 12 primary integration

The first DX12-focused integration passed the required Architecture and
full Debug suite on product digest `e1f920067a393f8bbb12abbcb987ee2ca7eddf216586b10bb46952daad8674da`.
See receipts `f1b791015305400ebb3f4663364f7d26` and
`53dd1dbef001495aa9944099992bae4d`. Later scene and performance iterations
need new receipts. Review the linked captures, measured preparations and
hashes in `build/win_x64_release/RealScene/quality-and-submission-01.json`.
The first wind and material optimizations match both the fixed street and
moving controls for all nine pictures. Paired plots are diagnostic only.
Proceed with the two-axis crown comparison, launcher validation coverage
and measured redundant binding work. Keep preexisting assets and Goldens.

## Earlier December 12 quality-first integration

The original PLAN.md remains the agreed M0-M7 plan. See the implementation
tracker at `Samples/RenderVerseSamples/UPGRADE_PLAN.zh-CN.md`. The user
prioritized DX12 development, retained Vulkan compatibility and asked for
explicit attention to leaves and intermittent street objects. Keep one
active gfx-24 and run builds and native work serially. The user requested
GPT-6.3 Astra medium for all new agents in this conversation.

The prior Debug source receipt below predates the current changes. Check
`feature_list.json` and run Inspect. Prior negative results remain recorded.
The same-executable static and moving Bistro evidence lives in
`build/win_x64_release/RealScene/Captures/*-paired`. The new masked wind
proof, room irradiance volume, conservative TAA and transient pool changes
are described in the tracker. The first ordered batching pair
`batch3-trace-{reference,ordered}` did not establish a performance gain.
Keep Auto unchanged. `wind2-trace` confirms the wind path but exposes
per-draw material allocations. Verify immutable material lifetime, deferred
submission, object snapshot isolation, same-camera and moving captures,
then update the Release gallery and run the documented gates. Retain
`build/RenderQuality1212` for pinned local bake inputs and experiments.

## Earlier December 12 integration checkpoint

The user resumed implementation and prioritizes visual quality. Earlier
requests to pause below are historical. Run Inspect before continuing. Keep
one coordinator and serialize builds and native tests. Preserve existing
worktree changes, approved Goldens and previous failures. See the active
ledger for commands and immutable Architecture and full Debug receipts on
source `bb8cfbdfc40e87e100af937ed14df126e4fa9e8c05a5d047e949f55482d07d6d`.
This is a development checkpoint. Shipping and final approval remain open.

Read `Samples/RenderVerseSamples/REAL_SCENE_SHOWCASES.md`. The Release gallery
and its lossless engine previews are staged. Under `build/win_x64_release`,
`RealScene/paired-qhd-01.json` compares 16 Release captures on executable
`836617EA4988`. `RealScene/seed-comparison.json` uses a later host for both
arms. Only four diffuse GI DXIL entry points differ. Ground and window
noise moved in opposite directions, so MIS stays optional. The integrated
smokes use `RealScene/Captures/integrated-*` on `79596A5629B9`. They cover
the six-second gorge route segment and 64 terrain chunks, Vulkan cinematic
room, off-camera alpha casters in Bistro and the Northline hero. The
Northline tick 480 replay passed as `upgrade-northline-baseline`. All four
fixed shots in `RealScene/integrated-recheck.json` matched the earlier pixels.
The later change affects only the gorge walkthrough and the long-run frame
budget in CaptureRealScenes. The final route on executable `A111E5E892DF`
passed DX12 cinematic tick 360 (`gorge-return-shore`) and Vulkan realtime
tick 3600 (`gorge-return-end`). The 35.14 s route ends looking downstream
and holds that pose for the rest of the run. It replaces the previous end
shot that showed the artificial limit of the water. Original failures are
retained. The intermediate tour frames have no independent visual approval.

Keep the local Pine Forest ZIP and Blender export under
`build/ShowcaseUpgrade1212`. The forest supplied textures and three tree
meshes. The independently authored terrain, creek and camera route still
need art review, especially sparse crowns and foreground branches in forest
and vista. Review the fixed images in `RealScene/Captures/gorge-bookmark-*`
before changing the authored density or sight lines.
The three typed nature channels use entity retirement. A published source
must be retired before attaching a new configuration to a fresh source.
Vegetation uses shared mesh data and the Direct wind path. Do not infer
verified instancing from the imported mesh count.

Next, after visual comparison, measure synchronous feature setup and actual
resource creation counts inside BuildRenderGraph. The room report at
`ShowcasePerformance/room-qhd-02/summary.json` missed the target on all
eight series. Vulkan averaged 32.11 ms of CPU graph construction, DX12
7.13 ms. These data do not isolate a specific allocation. Use the same
Release host for both arms, keep Direct and Auto unchanged, and verify
image parity before timing any optimization. Complete all-scene timing,
motion, memory and Shipping gates separately. Cluster geometry and a
surface cache are research options only. Vulkan graphics timestamps require
reset, write and resolve in one ordered submission. Prior M0 provenance
and Golden review limitations are still recorded below.

## December 12 scene resolution

Use **2K (2560x1440)** for all new engine scene runs, captures and comparisons, including Bistro. When reproducing historical results, pass the actual reference dimensions explicitly. Fixed-size test fixtures and approved Goldens have their own dimensions. Sample CLI, scene context, CaptureRealScenes and CompareDrawSubmission default to 2560x1440. Native DX12 room capture with no dimension flags verified client, swapchain and P6 size at tick 120. See build/win_x64_debug/RealScene/Captures/scene-default-2k-1212/study.json and Architecture 92c5be71a63e457f82433d0ef80b7615. Earlier measurements below used their recorded sizes.

## December 12 Bistro views and timeout diagnosis

Same Debug executable and cooked shader and asset hashes as the post-sky-fix Deferred hero. DX12 Direct High, 1280x720, EV100 0, seed 2612 and tick 120. The 900 s diagnostic runs passed with exact presentation and clean native queues. See build/win_x64_debug/RealScene/Captures/bistro-1212-comparison.json, bistro-1212-hero-regions.json and bistro-1212-frame-wait.json for captures, RGB differences and wait timelines. The native captures under bistro-1212-*-long each include launch arguments and elapsed process time.

The original 300 s street budget reproduced TimedOut at target 320 after scene readiness. December 2 failed at 366. Each wait uses the remaining time on a single pre-roll plus fixed-frame deadline. Between the first and last repeated velocity-buffer log markers the successful street run already spent 312 s. No CPU/GPU frame costs were inferred. For heavy Debug views use -ReadyTimeoutMs 900000. Defaults, scene content and exact tick validation are unchanged. The elapsed process duration includes startup and teardown.

Hero Forward+ versus the matching prior Deferred frame: 3.48 mean absolute 8-bit RGB difference. Bright edges on railings/foliage and soft blocky window and glass details remain visible. The three runs verify raster execution; no visual baseline approval or full Debug/Shipping rerun. Architecture receipt dec4c38d1b8d4ad7bd6d65cef9999acd on source edb0cc4a07c403cc6a3cd9e3ae127b3f0fcef4c255c3dc87666ae2998e9c67e4. Existing historical M0 approval constraints remain.

## Bistro validation paused at user request

The real Amazon Lumberyard Bistro sourced from NVIDIA RTXGI commit 6c3caa658d419a00866fcf6b387b0140c1950e17 passed RVXCook and full residency. Use build/BistroStudy/staging-report-r2.json for the package and licensing evidence. The 1024-pixel adapted texture profile preserves the authored hierarchy and repairs invalid tangents. Workshop and procedural roadside plans have been superseded for this visual study.

- A repeated-material sampler table exhausted the 2048-entry DX12 heap on the original host. The regression failed on snapshot 1024 and now passes with immutable native sampler table reuse. Skybox rendering wrote a finite depth that covered valid geometry beyond about 9.57 m at the hero camera near=.01/far=220. It now uses actual clear depth, inclusive comparison and no depth writes; reverse-Z and the no-depth case were exercised.
- Final native Deferred High Direct 1280x720, hero EV0, tick 120 is in build/win_x64_debug/RealScene/Captures/bistro-hero-depth-fixed. Fully resident scene: 5908 source nodes, 254 materials, 2909 rendered-scene objects, 1024 visible. Same-camera comparison: build/BistroStudy/depth-fix-comparison.json. Zero DX12 warning/error/corruption diagnostics. Seven focused tests passed (build/win_x64_debug/BistroFixesFinal.xml). Architecture de7b8aba4ac94e778621f874ad5bc735 passed on 5fa9f624e21000da317ace925b48fceed11176f6fedc70a3c750faf161335b55.
- Stop here. Do not start more work until requested. The pre-sky-fix overview attempt timed out waiting for frame 366 after presentation 365; no overview, interior or Forward+ post-fix acceptance. Full post-fix Build Truth, Shipping and non-Windows validation were not rerun. The earlier M0 historical identity and Golden blockers remain documented below.

## Service bay visual follow-up, December 2

The separately selectable service-bay demonstration is complete. The isolated ServiceBayCooked package loads the licensed Porsche, environment, room and service props together with an original generated B03 cabinet and tool wall. Actual DX12 High, 1600x900 tick 120 hero images and receipts are in build/win_x64_debug/RealScene/Captures/service-bay-final-deferred and service-bay-final-forward. The close-up is in service-bay-final-detail. Both focused registration tests passed, including the old cooked manifest. All three images were visually inspected and lossless preview bytes verified. Current Architecture receipt 136f7f93ca6b419fa26b8c40d82600bf passed on product digest 38b96f726f31e2b18ce36ff0d925c93f16f9ceee2a715ab7a740d743181d3712. No full Debug, Shipping or non-Windows gates were rerun for this separate sample change. Original gfx-24 blockers below still apply; older receipts are scoped to their recorded source.

## December 2 M0 blocked handoff

Current product fingerprint 7ea9bfff6b532ef4a6aeaeda419e2d3b657addd10acbb0cfb083118457335322. M0 blocked; M1-M4 have not started. Recovery index: build/M0-recovery-20261201/delivery-status.json. No approval, commit, or Auto policy change.

- The repository passing-evidence validator accepts 71/74 required gates individually. Of 54 missing historical primary artifacts, four were recovered byte-for-byte and 47 regenerated. Two historical recordedAt values were corrected from matching immutable receipts.
- Final Windows Debug/DX12 BuildTruth 21abd669f476430ba525229d214c60c9 (65 Architecture, 2203 Unit, 784 Integration, 88 Native), independent Architecture fd8e624cfb5a4ac49d5d6bdf8270d38d, Shipping a91769aaa5534672990b46d0d5e1bac5 (5/5) and hardware RT b1c777f33f6e4487b515f790823f0040 (3/3) passed. Native 3840x2160 GI EV1 tick360, High PBR Direct/GPU-driven parity and same-frame SSR/GI passed. Current-driver room PPM matched byte-for-byte across the GPU owner migration.
- Missing original reports and mandatory SHA-256:
  - build/win_x64_debug/RealScene/Captures/renderer-responsibility-final-1121/study.json = 4d652056654e6154adbe338ae6b77ab16e8e3d9f20db12d3d2bf873d0c788762
  - build/win_x64_debug/RealScene/Captures/room-mis-replay-optin-2603/study.json = 53c7dd522d30dd09f8984ca48cbf70e31dcef739d9f08fb0a353ddfbe272654f
  - build/win_x64_debug/RealScene/Captures/room-mis-replay-default-2603/study.json = 44078a691fe87643f82cb928e27c2b9ebc25411c7d2cc25adf371dc9486c6ad2
- All three reruns passed native checks but missed the independent historical PPM hashes. See the per-gate finalReplay entries in the recovery index. A 1440p historical PPM was recovered. The NVIDIA driver changed in the interim; causation remains unproven.
- Official approved-Golden checks stopped at manifest-semantic-mismatch before any pixel comparison (current 26 entries, approved 23). Both five-run candidate sets passed prepare/verify and await explicit human review. The official fixed-driver preparation rejected the new driver after five successful runs. A separate 621.40 performance candidate passed verification; it has no approval.
- Resume by verifying the original report bytes or reproducing the matching reference environment. Preserve strict comparison, perform the remaining formal platform qualifications, then Close. The current checkout stays at WIP=1.

## November 29 production GPU-driven depth fix

Each indirect depth batch now binds the frame and object descriptors after selecting its graphics pipeline. The multi-mesh integration test exercises two distinct PSOs on both Tier 1 and GPU Scene paths. It failed on the previous command order and passed on the production fix. DX12 High Forward+ PBR hero, 1280x720, 125 visible objects, seed 1009, simulation tick 120: production Direct and GPUResidentScene matched on all 921600 pixels and matched the original Direct capture. See build/PresentPolicyStudy/pbr-production-depth-20261129/acceptance.json. Auto policy was preserved. Windows Debug/DX12 203ce43cb6314b4c996dc5bfd17b5f9a and Architecture cb2e8defd867458a9f5a491d67d007d7 passed on source 406f3430872ecf42bccbf6edde69a9211776799941c779e8340fdadafc3473eb. This batch is complete. Existing gfx-24 follow-ups remain separately scoped.

## November 28 verification and PBR diagnosis

Desktop minimize recovery passed (surface-minimize-20261128), then Debug/DX12 72d86c99d7e9491f94ae03ee9897ec81 and Architecture 91eff919981148a2881df5b2a4614cbd passed on source digest 5dee70808bf4f01b9a48a984635acc8524006b5fd05d389a93c4be06fe3dd665. Only the source-reading integration test required text mode for CRLF. The reports supersede the stale/pending verification notes below.

High PBR single-variable diagnosis: moving the GPU depth-pass descriptor binds after SetPipeline in each indirect batch removes all 254692 differing pixels, matching both the standard and isolated Direct control. Diagnostics and unapplied patch are under build/PresentPolicyStudy/pbr-corrected-depth-20261128 and pbr-depth-binding-host-20261128. Tick-120 attachment pairs were completed; their longer series did not finish. No production render or Auto change in this investigation.


## Submitted but unpresented frames and draw-submission comparison

Active gfx-24 work. A DX12 hidden-window run previously hit Engine destruction with live ECS Worlds. The recovery probe now submits two frames, presents zero, reports a skipped requested frame and exits through normal engine shutdown. Run artifacts: build/PresentPolicyStudy/hidden-recovery-v1 and build/win_x64_debug/PresentPolicyFocused.xml. The 25-instance Forward+ low comparison passed exact capture parity and all 360 CPU/GPU rows (build/win_x64_debug/DrawSubmission/submission-grid-final/summary.json). PBR High at 125 instances differs in 254692 pixels and cannot qualify Auto. The 1000-instance stress scenario stopped at its incremental extraction readiness requirement. PBR pair 3 additionally exposed a minimized 0x0 native surface that prevents new publication (target 23, presented 22). The global shutdown fallback now includes this case. User asked to pause after the adjustment. Native minimize recovery, final full Debug/DX12 and Architecture receipts remain pending. Auto is unchanged.


## Room environment MIS experiment verified

Environmental MIS samples a four-sector luminance guide inside the cosine proposal, weighted by the exact mixture density. Applied to primary and later diffuse events, including diffuse continuation of reflected rays. Original primary GGX retained because weighting its finite-sample ratio changes its expectation. Broad sphere/hemisphere choices were rejected by the paired data.

Four paired hero captures, 1280x720, EV1, tick120. Window-frame RMS decreased 1.58%, floor-region RMS increased 0.44%, mean luminance changed +0.136% and -0.001%, respectively. Leave-one-pair-out window range 0.074% to 3.112%; floor range -1.491% to +0.425%. Current standard cook is default-disabled. Seed 2603 standard and opt-in replays each matched their respective reference bytes. Scope is the DX12 room, not general scene variance.

Report: build/win_x64_debug/RealScene/RoomMIS/diffuse.json, preview diffuse.png. Experiment shader root: build/win_x64_debug/RealScene/RoomMIS/lobe-mis-optin/Shaders. Rebuild the opt-in artifacts with CookRoomGIMIS.ps1 and capture via -CookedShaderRoot and -RoomGISeed.

Debug receipt 321aae7d7c854bd5854cec6baab1b455; Architecture 1ea0186c2c0d45ae96f480d784262e05; product digest 2489532f19b9f39cc8c303bc6ffc9bccbfdecf94ccdc0da03f1917fe15541202. This experiment is verified and the broader gfx-24 remains active.


## Verified renderer responsibility refactor

SceneRenderer now delegates composition wiring, prepared draw state, the two GPU-driven lanes, RT budget/scene recording and presented evidence. Pipeline families for raster, deferred/lighting effects, post-process and RT are injected into the compatibility facade. Foundation owns shared shader loading, bindings, hashes and state storage. Compatibility constructors link through Composition.

Debug aa41272344ed44d1abbdf6c8a00fc592, Architecture 4b67950772fe42f583be124d7580a52b, Shipping 8dfee3ce144347b39e8b3eac40498ce2; product digest f90a14f34296304fe5609c7ede24d344353c9b94f7eeb89e673b149ac01845f6. See feature_list.json for commands and evidence. Resume the GI and separate 4K work described below. gfx-24 remains active.

## Completed renderer refactor stage 1 (2026-11-07)

Readiness: handoff, non-complete. This batch passed; gfx-24 remains active.
SceneRenderer no longer includes or looks up concrete FeatureAdapters. Existing
DefaultRenderComposition owns default feature construction, typed record inputs,
readiness/PassChain/receipt aggregation and semantic lifecycle forwarding.
Exact submission-token admission, all-history preflight/commit order and frozen
probe-source ownership were retained. Five focused behavioral regressions and
recursive ownership guards cover the new boundary. Two old source-location
assertions were migrated; the initial failure logs/JUnit remain under
build/SceneRendererCompositionStage1/ and build/win_x64_debug/SceneRendererCompositionStage1/.
No PipelineCache implementation, shader, algorithm, backend or CMake change.

Final immutable receipts:
- BuildTruth.240a23b993444deeac0b0e8f2383afee.json
- Architecture.ea90e43f5d5a494085ea7c291e5f6e0f.json
Source digest: 2b6d9405fc89e5ce4953eee96017258136716bfdfa2e3b1556ed5834bb0f1724.
Exact commands/artifact hashes are recorded in feature_list.json.
Debug evidence uses real RTX 4070 Ti/DX12 without backend/software fallback.
Cross-platform and Shipping gates were not rerun for this batch.

Next planned batch: split PipelineCache shared infrastructure within Foundation;
move each family only after its consumers have migrated. Preserve all earlier
GI sampling and separate 4K follow-up below. No commit/push.

# Session Handoff

## Latest retained change: reflection proposal (2026-11-06)

DiffuseGITransport.hlsli now extracts RVX_ProgressiveTransportSample and uses it
for primary reflection prefilter sampling. Diffuse sampling math is unchanged;
later bounces still independently permute indices to avoid path correlation.
This is progressive coverage, NOT environment importance sampling or MIS.
Focused energy/occlusion/direction GPU tests and native 1440p EV1 tick360 pass.
Artifact: build/win_x64_debug/RealScene/Captures/reflection-sequence-nov06/
(includes comparison.json and native floor-comparison.png). Display floor mean
changed ~0.5%; one image pair cannot establish variance reduction. Do not claim
a major visual improvement. Denoising/default exposure unchanged.
Final receipts: BuildTruth.573d3295b7a5429ca52a0dc80bfaf3aa.json and
Architecture.9a472afcb870412388baa8b0f33f766b.json.
Digest: 80d34fe8a85b1a0b219fd6c87eab58ecf80b0496c580fe7f12819e4e59976174.
Next: environment importance sampling with PDF/MIS energy tests, then multi-seed
variance comparison. 4K extent failure remains unresolved. No commit/push.
Earlier entries below are historical where superseded.


## Latest experiment: fine-only spatial filter (2026-11-06)

Tested removing the second wide pass only for materialized indirect radiance.
Focused native filter/transport passed; 1440p EV1 tick360 capture succeeded under
Captures/detail-fine-nov06. Visual review rejected it: little detail benefit and
ceiling neighbor display delta0.0039422 versus0.0020575 baseline (not a pure noise
metric). The production edit was reverted and restored host/native targets rebuilt.
Final Verify: Architecture.b8efb4f3176744d28a5d25345bb82cff.json. No new quality
claim, commit or push. Next prioritize source variance reduction (environment
importance sampling/MIS), not simply less filtering. Keep the rejected image and
logs as evidence. Earlier 4K extent failure remains unresolved.


## Latest investigation (2026-11-06)

No production edits. Inspect confirmed current Architecture receipt. Native 4K
study rt-detail-nov06-4k failed: window creation requested3840x2160, but
WindowSubsystem/SwapChain initialized3840x2130. RenderSubsystem.cpp:2000 correctly
rejected capture extent mismatch; no PPM exists. Native queue errors/warnings0.
Preserve failure evidence under build/win_x64_debug/RealScene/Captures/. Next
implement explicit resolution-safe/offscreen capture or verify a supported window
mode; do not weaken extent validation or call the smaller surface 4K. Then resume
noise/detail optimization. Feature active, not blocked; no commit/push.


## Current result (2026-10-31)

Branch codex/runtime-architecture-validation, HEAD 5bb6479a. Active, no commit/push.
Preserve protected exclusions in gfx-24.scope.exclude (AGENTS/CLAUDE,
Docs/README and engine-capabilities, ViewData.h, GPUSceneRaster.hlsli, deferred
backends). Never delete .codex-validation or user assets. No delegation requested.

Implemented enableLitReflections in RenderRayTracingSettings. It requires GI,
Deferred/TAA and no competing SSR/legacy RT reflection. Record-time admission
rejects punctual lights. It traces actual texture/material/transmission and
secondary diffuse lighting from environment/emissive sources. Primary selected
lobe uses GGX split-sum prefiltering, not full microfacet path tracing. Existing
Hybrid reflection shader remains material-response-only; this new opt-in route
shares the GI scene transport instead. Other lobes retain their prior IBL.

The immutable record explicitly switches irradiance/materialized-radiance domain.
One receiver-owned stochastic history carries materialized diffuse+selected specular;
composite subtracts both exact raster baselines once. Combined radiance filtering
uses material identity to preserve boundaries. Output-domain changes reset history.
New GPU reflection-ray counts flow through the narrow scenario diagnostics projection.
Room beauty --room-gi enables it and disables SSR; diagnostic diffuse views remain
pure GI. Missing reflection dispatch evidence fails readiness/capture.

Progressive history uses alpha counts bounded at 256. Scene/IBL revisions and
intensity changes reset it. Canonical unjittered camera+scene+IBL equality proves
an identity receiver grid, avoiding residual velocity reprojection on static views.
Camera/scene changes reset; native motion, reactive, depth and sample-count cases
pass. The first per-pixel-motion-only candidate produced blotches and was rejected.
Its full validation rt-lit-build-truth.log was cancelled during Unit; no pass claim.
The final rt-static-build-truth.log round passed all lanes.

Evidence: build/win_x64_debug/RealScene/Captures/rt-static-oct31-*
(native640, EV3 1440p control, EV1 1440p tick120 and tick360 display candidates).
Study: Captures/rt-lit-study-oct31/analysis.json, overview.png, details.png.
Images are engine output; previews/crops are labeled. EV3 remains default.
Capture inventories match current executable and all cooked shader bytes. They
lack capture-time full-source fingerprints; final source binding is the full
Debug receipt. A test-only algorithm include was added after the captures.
Reference is the native 720p Tungsten image under assets/models/grey-white-room/
reference, an approximate converted-scene comparison, not an approved Golden.

Local gates: 65 Architecture / 2184 Unit / 776 Integration / 87 DX12 Native;
additional hardware transport case covers 18 fixture scenarios. Material-edge
native filter and extended history alpha/count tests pass. Exact commands/hashes
are recorded in gfx-24. Final receipts:
BuildTruth.21b2289c08cc4bd28bcfa799bd999e29.json
Architecture.87ac7fcc9f034613852ce9e950bb381a.json
Source digest: ada4b564eeb0cad99f0b6116c39984abfb4a5dcc1c9fc77fef944791929ad4dd.
A transient generated-asset publication access failure passed after rebuild;
no user data was removed. Earlier compile/target errors remain in logs.

Quality improved materially: the broad pale floor environment patch is gone,
wood and broad indoor/window reflections remain, and the static 360 image is
smoother. EV1 is a separate exposure study, not evidence that exposure alone fixed
lighting. Remaining: texture/detail softness, residual variance, glass/refraction,
multiple specular bounces, punctual and skinned transport. Current path is qualified
locally for this static environment/emissive room, not production performance or
general dynamic scenes. Shipping, Linux/macOS and RT production qualification were
not refreshed. No Golden/baseline promotion.

Next: reduce variance with environment/light sampling and inspect rough-response/
material detail against the pinned reference using the EV3 control. Dynamic history
and performance need dedicated qualification before broader product claims.
