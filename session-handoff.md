<!-- harness-handoff: gfx-24 -->

## G2.9.5 and G2.10 · 2026-12-25

- Read [budget](ArchitectureReview/G295.md), [per-frame view](ArchitectureReview/G295.html)
  and [decision](ArchitectureReview/G210.md). build/G295/accepted.json binds
  3,840 frames in 32 runs. 19 images across four stock scenarios matched,
  and six compact controls matched the earlier full audit. 2,880 active
  frame completion values match GI. No attempt to ship this experiment.
- The seed-2603 seam settled run has four single-frame outliers but met the
  per-run FPS and P95 thresholds. Restore shortened the return GPU window
  in all eight pairs but improved whole-run Present means only in four.
- Next follow the geometry route N0. Verify the 211 and 212 outcroppings
  on Rainfall Gorge before choosing any geometry optimization. Do not push,
  alter unrelated inputs or enable new rendering defaults.
- Earlier notes are historical.

## G2.9.4 conservative invalidation · 2026-12-25

- [Study](ArchitectureReview/G294.md) and [site comparisons](ArchitectureReview/G294.html).
  Eight GPU diagnostics against the G292 base did not establish a single
  safe 64-sample block. Three captures used other slot numbers, with exact
  semantic support and RGB equality. Keep the original raw negative log.
- Final proof-host is distinct from the first exploratory sweep-host.
  build/G294/returns.json covers 18 runs. The saved A field is valid only
  in this pinned scene. It does not cover mutable textures, new camera
  angles, other moving actors or arbitrary object updates.
- G2.9.5 next: assess complete frame throughput at 2K with a quiet host.
  First confirm image controls, document residual telemetry and distinguish
  CPU, GPU critical path and Present intervals. Preserve stock versions and
  previous isolated lab results. Leave the four pre-existing changes alone.
- No publication. Earlier notes below are historical.

## G2.9.3 material boundary · 2026-12-25

- [Study](ArchitectureReview/G293.md) and [finite segment controls](ArchitectureReview/G293.html).
  The final 24 runs at build/G293/accepted.json bind alpha stop and single,
  plus guard opacity. The direct reference matches the earlier G291 captures.
  No single-layer or opacity experiment was enabled in the product. Preserve
  the existing edits and unrelated receipt archives. No remote operations.
- G2.9.4 next. Evaluate local invalidation conservatively using the actual
  moving-cart scene and both the primary and lamp segments. A matching
  material slot is insufficient. Retain fallback and the G292 reference.
  Do not reuse partial generations or relax exact-submission checks.
- Earlier entries below are historical.

## G2.9.2 dynamic Bay occlusion · 2026-12-25

- Read [study](ArchitectureReview/G292.md) and [measured masks](ArchitectureReview/G292.html).
  Runtime ownership fix 456fb1e4 protects the three instance upload streams.
  Only DX12 was exercised on hardware. The acquired-image abort case was
  simulated. The private pool does not replace submission provenance checks.
- Actual runs are archived under build/G292, including accepted.json,
  holds.json, 28 measured captures and two optional parked stills. A
  control at tick 64 was rejected by the manifest. The parked-B host uses
  approved tick 120. Old static reports remain in build/G291.
- The CPU overwrite red case became green on the corrected runtime. The
  initially empty bar in the viewer is intentional. The revised test
  exercised all 720 profile/width/tick states. Release and 5 hardware
  checks at 45edc05f include pre-existing local checkout edits.
- G2.9.3 starts by distinguishing alpha coverage from actual thin
  transmission on the initial and lamp segments. Preserve all previous
  steady and motion controls. Do not change GI defaults, push, or stage
  AGENTS.md, CLAUDE.md, Docs/README.md or BACKEND_ANALYSIS.md.
- Prior entries below are historical.

## G2.9.1 static receiving surfaces · 2026-12-25

- Local commits d7b43443, c02b4897 and ba28dbc7 hold the isolated shader/host,
  numerical audits and [study](ArchitectureReview/G291.md). Use the
  [offline viewer](ArchitectureReview/G291.html) for measured coverage.
  Run "coverage_suite.py <fresh-prefix>" under the Northline lab to
  print the matrix. Raw local results are in build/G291/results.json.
- The static 32x8 cosine field passed the three-material seam. Preserve
  G1 fallback and both negative controls. No promotion to default rendering.
  G291 hardware suites and Release evidence are pinned to ba28dbc7,
  product 0c47be8435aa, including the pre-existing checkout edits.
- Next investigate TLAS instance/metadata upload reuse on an incomplete
  Graphics point before G2.9.2. Use the independent cart model in the
  floor and seam shots, hold the actual lamp fixed, validate visibility,
  actual motion, fallback and rebuild. Keep the unrelated edits and all
  unrelated receipt histories. No remote publication.
- The earlier checkpoints below are historical.

## Local checkpoint after G2.8 · 2026-12-25

- Local code and documentation commits 06a1b79c through 2ed3b391 split
  runtime diagnostics, graph ordering, GPU fields, optical studies and tools.
  No remote operations. Keep AGENTS.md, CLAUDE.md, Docs/README.md and the
  pre-existing BACKEND_ANALYSIS.md deletion outside the review commits.
- Hardware probes 0ca248e45dec4749b50c426d84d68e73 and Architecture
  6bcaa289532246e7aac7647b11d29b4f correspond to the reviewed worktree
  b1403fdce6fe before the split. Stock runtime ABI and diagnosis boundaries
  are in the individual studies. The updated 120-frame Bay validation was
  pixel identical to the earlier two-pose run. The UTF-8 self-test passed,
  excluding the symlink case unavailable to this Windows account.
- Refresh the roadmap and start G2.9.1 using matched multi-surface
  references. Keep all GI variants opt-in and preserve the G2.8 controls.
  Prior entries below are historical.

## G2.8 Northline RGB and RenderGraph ownership · 2026-12-25

- Read [study](ArchitectureReview/G28.md), [interactive local view](build/G28/G28.html)
  and [13-run evidence](build/G28/accepted.json). HEAD 4860a5fd5bbf plus
  uncommitted current and prior work. Preserve AGENTS.md, CLAUDE.md, Docs/README.md,
  the earlier deletion of BACKEND_ANALYSIS.md and all unrelated changes.
  No commit or push. No running jobs.
- Final product digest b25d3f2519e9198e9553a96f107467a228c156f5ba15c7d9bdf8e0cf2bbb263a.
  Release Architecture b6c282e11153423a869a58eeb7c1b36c, Build Truth
  13a2103b49414010b64419ceef93206e, RT transport cd49e385c8cb4ffc98950015fcbb0776
  and probe suite f534dbd419b0409089022182ad75d0a0. Exact commands in g28-*.
  [Stock 2K parity](build/G28/stock1/result.json) includes 19 pixel-identical frames,
  but Northline object/transparent IDs still vary across processes.
- A DX12 1047 validation fault on depth exposed an ordering risk. First
  pinned depth in an isolated test binary. The final code has no such pin.
  The shared RenderGraphCompiler now orders ownership of read groups.
  Both texture and buffer reachability regressed in the previous code.
  Focused graph tests, ordinary planner Bay runs, repeated 9457 and full
  Release passed. No claim of an exclusive cause or other native backend.
  Early loading-view data were invalid, so the trial starts at the
  deterministic station epoch with actual placement and camera.
- The Bay reference and two-pose cache are experimental only. Keep the
  separate host and shader ABI paired. The persistent field excludes
  unsupported coat/transparent contributions. Do not generalize the small
  fixed wall to full-scene speed, memory or optical accuracy. Next validate
  real moving occlusion, material limits and full-frame costs. The original
  roadmap and independent visibility track remain in scope. Earlier entries
  are historical.

## G2.7.1 local display stability and G2.8 Bay control · 2026-12-25

- [Results](ArchitectureReview/G271.md), [31-input matrix](build/G27/temporal/qualified.json)
  and [paired metrics](build/G27/temporal/verified.json). Stock exposure, 2K
  and G1 counterfactual retained. No default renderer or cooked product
  modifications. No commit or push. Keep pre-existing AGENTS.md, CLAUDE.md,
  Docs/README.md changes and BACKEND_ANALYSIS.md deletion. No jobs running.
- Release snapshot babf6d1ba0ecee2b710f1ed9d061ec3a437a5b92ff07e4bd8027408401a9b0a5 at
  HEAD 4860a5fd5bbf plus worktree. Architecture 27fb09fdf5e64f88a181df230c2fb525,
  DXR transport bcaa7834bb0b429da3159391b726e5dd and probe suite
  0b064ae6baa44f3984c822d3f7e8f6e1. See g271-* gates. The last full Release
  gate belongs to G2.6. Windows startup exception before the renderer in one
  G1 run was retried at a fresh location and not explained.
- Candidate taa-g on taa-host3 passed the room optical and presentation
  thresholds. Negative alpha is restricted to this RawDiffuse diagnostic.
  No general alpha contract or frame-time benefit. Relighting transient,
  remaining dark-side peaks and general disocclusion need further work.
- [Bay raster sensitivity](build/G27/temporal/bay-response.json) uses
  build/G27/temporal/bay.py and a separate local executable. Stock vs
  enabled hashes agree for all three frames, runtime object IDs vary.
  Next G2.8 establish a selected warm 300 cd RGB spotlight reference with
  the actual cone, material and visibility. Keep all other lights and
  compare verified surfaces before attempting caching. Earlier notes follow.

## G2.7 live Hero camera qualification · 2026-12-25

- Read [G2.7](ArchitectureReview/G27.md), [reproduction](Docs/build-truth.md)
  and [overall roadmap](ArchitectureReview/OptimizationPlan.md). Changes this
  phase are standalone RoomCamera test sources and documentation. No changes
  to ordinary engine binaries or rendering defaults. No commit or push.
  Preserve prior dirty files, including AGENTS.md, CLAUDE.md, Docs/README.md
  and the earlier BACKEND_ANALYSIS.md deletion. HEAD 4860a5fd5bbf.
- Final source 16963589ce19551de3973efec54bd20a1d6497fcedf250e9e8e1b80d431867f6.
  Architecture b432d3a056f6499b8ea593837418ee6f, DXR transport
  00f5241a1cd9473e8668f926cd9127fc, resident qualification
  9be1d76f15c548759f811f1512ffc051. See g27-* commands. No full Release
  rerun this phase. Last full Release belongs to G2.6.
- [Final 2K Hero pairs](build/G27/optics.json) and [partition](build/G27/edge.json)
  use the isolated host5 and cook5. [Captures](build/G27/captures/results.json)
  preserve actual RGB. Ordinary production shaders and the stock executable
  cannot use this diagnostic ABI. Keep normal scene queue policy. Forced
  whole-frame GraphicsOnly hit vertex/index state errors. Only the probe
  chain is pinned to Graphics in the successful runs.
- Linear response, physical zero and fallback verified. Mixed zero/lit
  cells require the G1 fallback in the tested shadow-only plane. Do not
  promote. Final displayed mean fell and cross-seed RMS rose under stock
  TAA despite correct scene-linear contribution. [Ablation](build/G27/measure.json)
  removes presentation clipping and shifts both baselines. Next separate
  stochastic residual history from low-frequency light and test camera motion
  before Northline. This experiment still runs all G1 rays. No live GPU jobs.
  Earlier handoffs are historical.

## G2.6 adaptive dispatch and measured lighting response · 2026-12-25

- Read [G2.6](ArchitectureReview/G26.md) and [local comparison](build/G26/G26.html).
  HEAD 4860a5fd5bbf with uncommitted prior and current work. Preserve the
  pre-existing AGENTS.md, CLAUDE.md and Docs/README.md changes and the
  BACKEND_ANALYSIS.md deletion. No commit or push. No jobs left running.
- Final Release source 2bf4df4e17675c2130f880fa3cc0d68e63c08fa48054f3952ac811c05d694131.
  Architecture 04744631d3a94f008689c1a3922c737e, Build Truth
  1f11aff15abf4819883c46487e16f00d, transport
  991d187ac5894e6aac97b60ce1671831 and probe suite
  a74f659252b6468dbb0abe8db304545d. See g26-* for exact receipts.
  Four rotation runs on bb6164ea9c8d before documentation changes are
  preserved under build/G26. Earlier two-ray differences on fixed schedule
  led to precise tile endpoint evaluation and strict per-site ray checks.
- Fixed, early, packed and guarded overlap schedules remain opt-in lab
  comparisons. Overlap lowered mean move and settle delay but dense moves
  were slightly slower than fixed. Timings end at accepted Present return
  on the hidden diagnostic swap chain. Continuous changes still fall back.
- G2.7 preflight used four archived G1 Hero controls. Check
  [projection](build/G26/projection.json) and [bounds](build/G26/bounds.json).
  Projected counts differ by up to two pixels from historical GPU counts.
  Use a conservative tile dispatch with per-pixel world position and normal.
  Reproject for any camera or surface change. The historical rectangle is
  not a universal mask. Next integrate opt-in real room camera shading and
  compare matched seeds with G1 before Northline. Keep the original roadmap
  and the independent geometry track. Earlier sections are historical.

## G2.5 resident field and RenderGraph · 2026-12-25

- Read [G2.5](ArchitectureReview/G25.md) and [overall plan](ArchitectureReview/OptimizationPlan.md).
  Branch HEAD 4860a5fd5bbf plus uncommitted prior work. Preserve AGENTS.md,
  CLAUDE.md, Docs/README.md and the pre-existing BACKEND_ANALYSIS.md deletion.
  No commit or push. G2.5 remains opt-in. No live scene GI replacement.
- Release product digest 2581ade1d0244609fcb738a9babb1cce77345ebd39d0acf8050f90dfa1adb75a.
  Architecture b05d318e3cad45f48236a1c7b464c4e7, Build Truth
  67dd169eba984e5ea451f6cc0b5daa0e, DXR transport
  a7250692ecc1444faa4a75ea4058f242 and probe suite
  cf8e1ac5d9374686bf323d392e185264. See g25-* ledger, earlier failures
  retained. The abort regression now closes the context before releasing
  GPU resources. RHI inventory includes all 16 new holders.
- [Matched default-off images](build/G25/parity3/result.json) use the earlier
  C6 stock and current cooked hosts with identical assets and shaders.
  Borderless 2560x1440 was necessary. All 19 pairs matched pixel for pixel.
  Northline object and transparency hashes varied even on the current binary.
  Reverse pair matched those hashes. Draw-plan hashes also varied on Bistro
  and Gorge. Do not claim deterministic object order or full replay parity.
- Next measure early completion for the 18 anchor-only cases, then compare
  GPU compaction with a fixed 32-site budget. [Schedule bounds](build/G25/schedule.json)
  are models only. Even ideal packing leaves P95 at 10 slices in this set.
  Keep G1 reference, whole-field validity, exact presentation and motion
  fallback. Before promotion test opt-in room camera pixels and continuous
  motion. No running jobs. Earlier sections are historical.

## G2.4 qualification and readback trial · 2026-12-25

- Read [extended study](ArchitectureReview/G24.md) and
  [local per-case comparison](build/G24/G24.html). The working tree is
  4860a5fd5bbf plus uncommitted F1.1, G2 and earlier changes. No commit or
  push. Preserve AGENTS.md, CLAUDE.md, Docs/README.md and the earlier
  deletion of BACKEND_ANALYSIS.md.
- Snapshot 01a7fc7586f3510e9d4c7d6eaa9668a7c298ab76008f3c0926f4763d801fde8b. Release Architecture
  26c87bacbc144eb89b898b220e9c5176, hardware transport
  ebf92a642f4045e997c6de0bdbe01d86, probe suite
  ec2cd7fdbd414d95adc14315c16a12ca. Exact commands and outcomes in g24-*.
  Four final processes in build/G24/final-metrics.json compare identical
  receiver sets. The earlier summary parser failed on the enclosed marker.
  The corrected parser and both eligibility checks passed.
- The existing 30 G2.1 controls remain. Do not generalize the 8-row wall
  rule. On 38 new layouts the receiver-space fallback meets the frozen
  accuracy target but real-time cost is not established. Presentation
  dispositions are injected after real DXR completion. Continuous motion
  currently holds static fallback. The GPU reduction trial is separate
  from the 32-site temporal slices, with mixed latency for small batches.
- Next isolate nonblocking GPU-resident RenderGraph integration. Require
  real multi-frame ownership, no stale commits on motion/cuts, and 2K
  default-off camera parity before wider use. Keep G1 as the optical
  reference. No background jobs remain. Earlier handoffs are historical.

## G2.1 hardware prototype and follow-ups · 2026-12-25

- [Probe study](ArchitectureReview/G21.md) and [local readback](build/G21/ProbeStudy.html).
  The original branch is still at 4860a5fd5bbf plus previous offline, F1.1
  and current worktree changes. No commit or push. Preserve AGENTS.md,
  CLAUDE.md, Docs/README.md and the earlier deletion of BACKEND_ANALYSIS.md.
- Product digest c28061870bc44487c2183a9a7730ee281593855f081a0b2fe759d4f7deb0da5b. Release Architecture
  7a7d379f23094c9ca659b6f3a154acab, required transport
  a785616574734e638df7a7ae3b7ced29 and standalone hardware probe
  e6d909bcbb174a85b4f55ca1ac4dfff6. See g21-* entries for commands and artifacts.
  The existing hardware tree is build/win_x64_gfx24_hardware_rt_release.
  No product renderer changes. No background tasks remain.
- The DXR patch uses actual opaque room geometry with added black X dividers.
  Keep the exact visibility solution. Both sparse direction variants failed
  quality checks. Four balanced runs support a lower Y integration budget
  only on this patch. Next challenge horizontal and oblique blockers and
  motion, measure temporal response, then evaluate GPU-resident updates and
  fallback before any production switch. Do not extrapolate these times to
  a whole volume or to a full frame. Earlier C6/D2 notes below are historical.

## C6 and D2 experiments · 2026-12-24

The F1.1 handoff below is historical. Use the current [C6/D2 report](ArchitectureReview/C6D2.md)
and the c6-* and d2-* ledger receipts first. Local uncommitted changes remain
on 4860a5fd. Preserve AGENTS.md, CLAUDE.md, Docs/README.md and the pre-existing
deletion of BACKEND_ANALYSIS.md. No push or commit was requested for this round.

- Release Architecture 1b7c0d6ef9514c99943b335b05131359, product ac44c6a5298183c3c031dbc48e07954c41e1b1589e418f4c77e921850bb9c124.
  The new files are offline tools, their tests and the study report.
  Experiments used private program copies or shader roots in build/C6D2.
  The production renderer and compiled host remain at F1.1.
- C6 rejected after 22 equal image pairs, 300 matching transcript frames
  and four ordinary A/B pairs. Do not splice an ordered final digest.
  D2 use untouched static controls. Do not deploy fixed screen rectangles.
  G1.5 bounded first rays failed to save time consistently on the moved lamp.
- Next G2 compare actual visibility to the idealized near-wall model at
  0.25 m. Start with one room and full invalidation, fail back when support
  is insufficient. Verify moving blockers and budgeted updates before G3.
  Still open: continuous display response and rare host scheduling gaps.
  Keep the earlier rendering defaults. No background jobs remain.

## F1.1 · 2026-12-24

- Active on `codex/runtime-architecture-validation` at `4860a5fd` plus
  uncommitted changes. F1 was pushed. No F1.1 commit or push requested.
  Keep the four unrelated changes below. Use the existing Release tree.
- Read [F1.1 evidence and next steps](ArchitectureReview/F11.md).
  Product digest `c39f93bbf773667b065fb6f312c9e14c56502a54106f17c68c411ef49d003b86`.
  Windows x64 Release Build Truth `1cd51019fa454beea7c7b21a67e466e4`,
  Architecture `886078ff5f3d4e69aee2461c1a44c577`.
  The ledger contains the commands and matching receipts. Keep the
  failed synthetic fixture attempt and its corrected rerun separately.
- Next C6 investigation targets the ten camera reprojection ticks. The
  two diagnostic traces agree on the reuse misses. In each of 16 ordinary
  runs the same positions had higher median recording time than the rest
  of ticks 61–360. See `build/F11/projection.json`. This is a correlation.
  Measure reusable ordered ranges before adding a cache. Preserve exact
  draw order, primitive identity, resource generations and readback. Stop
  if ordinary paired comparisons do not justify the cost.
- Retain Tick 138 (98.01 ms interval) and Tick 140 (18.89 ms recording)
  as separate open observations. No queue, scheduler, GI, or default
  shader changes. Continue to D2/G1.5 per the master plan.

## F1 release review · 2026-12-22

The F1 milestone ends with the module split on `codex/runtime-architecture-validation`
and a separate ledger commit. The user authorized a normal push of this branch.
Use `git status -sb` and compare HEAD to origin before resuming. No later
optimization stage was started. The broader gfx-24 feature remains active.
Earlier failed runs and unexecuted checks keep their original status.

- Read [F1 release review](ArchitectureReview/F1ReleaseReview.md) first.
  The 21 implementation, test and documentation commits run from
  `1e5959e933` through `4e5c0f2548e8`, based on `baa3afe5`.
  See `f1-close-*` in [the ledger](feature_list.json) for exact commands.
  The integrated [Architecture receipt](.agent-harness/receipts/Architecture.8aa2756c70a44c30acdbb6d65a94a65a.json)
  records the local product digest `c77ea86b143ceaaa4ae5320cce09f17b143f475ceca553b7317da6db4c0b5415`.
  It includes local workspace differences and checkout line endings. A fresh checkout
  requires its own verification. Keep AGENTS.md, CLAUDE.md, Docs/README.md
  and the local deletion of BACKEND_ANALYSIS.md out of this delivery.
- C5 used source `21b077b2fd2c` and Release executable `199da4726608`.
  See `build/RenderAcceptance1220/C5-acceptance.json` and `G1-acceptance.json`
  on the original workstation for the two distinct historical gates.
  F1 adds incident review, naming, header ordering, line-ending cleanup,
  focused Release and Debug checks and a fresh Architecture run.
  The earlier full gates and timings belong to the corresponding snapshots.
- Keep the default Direct and Auto policies. The point-light estimator and
  empty-footprint SSR variant remain opt-in. Hardware device loss and
  non-Windows performance were not established.
- If Bistro skips presentation again, retain the first native status and
  window state for the exact target. Preserve the failed series separately.
  If the room stalls again, trace host stage boundaries and scheduling.
  See the F1 review for the measurements and limits on attribution.
  Confirm the next work item against the overall plan before implementation.

Use a UTF-8 PowerShell console so Git paths with Chinese names retain
their exact spelling in the source digest. Run the following on the configured tree.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\init.ps1 -Mode Inspect -Preset win_x64_release -BuildDir build\win_x64_release -Configuration Release
```
