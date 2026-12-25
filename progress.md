# Agent Work Progress

2026-10-24 RTGI foundation resumed: DX12 returned 2176 native TLAS bytes;
the backend now checked-aligns result allocation to 2304, preserving RHI's
strict 256-byte contract. Transport/composite fixture passes 13 GPU scenarios
(one CTest case); nine existing DX12 RT regressions pass. Exact diffuse
replacement helper preserves other lighting and rejects invalid inputs.
Room material extension metadata, strict hit-texture evaluation, separate
raster diffuse exports and a composition-owned GI/history pass remain pending.
No room GI effect or completed capability is claimed; no commit/push.
Final full Debug passed 65/2177/775/86 with receipt
BuildTruth.fea056f34b4d4f8aa380ecff2f422fa2; canonical Architecture receipt
9f776627461d4af7abf6cc925e6b0bc7 binds the same source. Task remains active.

`feature_list.json` is the authoritative current state. This file is a bounded
decision and outcome log, not a second status ledger or a command transcript.
Keep at most the ten most useful recent entries.

## Recent entries

### 2026-10-24 - Authored scene reference checkpoint; RTGI chosen next

- Pinned Tungsten reference; fixed Lambert normalization and missing clearcoat
  reflection, added independent selected-lobe guides and bounded SSR spatial
  denoising. High environment is explicitly cooked, not inferred from runtime
  quality. Real room captures pass both raster paths but do not match reference.
- Full Debug receipt 2fb7d257b41944b59c28c12e82233d27: 65 Architecture, 2177 Unit,
  775 Integration, 86 DX12 Native. Canonical Architecture receipt
  f3a12988d1514a1b97d601ff942bcfc3 matches the source. Exact records in gfx-24.
- User chose real-time RTGI next: physically lit secondary hits, one diffuse
  bounce/sky visibility, exact diffuse replacement and present-qualified
  denoising; DX12 first, Vulkan parity next. RTGI is not implemented yet.
- No commit/push/Golden promotion. Shipping, GFX26 visual temporal refresh,
  performance and remote qualification remain pending; no threshold changes.

### 2026-10-22 — GFX26 strict local temporal closure

- Glass-local MAE <= 0.0005 unchanged. Forward+ clear/rough:
  0.0003878385 / 0.0001682968; Deferred: 0.0003956583 / 0.0001889609.
- Current Debug, Shipping and qualification receipts are in feature_list.json.
  Vulkan transparency/reference 16/16 passed; 14 cooked artifacts plus source
  fixture were byte-identical across independent cooks.
- Commit GFX26 only after final verification; no push; pause GFX27+.
  Golden promotion, idle performance approval and remote CI remain outstanding.

### 2026-10-02 - GFX26 final validation and review candidates

- Main transparent temporal composition, presented material / texture / LOD
  history and matched depth-motion capture are wired and tested.
- Five fixed 4070 Ti runs meet absolute budgets. User keeps the noisy baseline
  unapproved until idle calibration. Ten visual series produced review candidates.
- Final Debug exposed diagnostics dereferencing an absent logger. Guarded all
  new composition diagnostics; complete focused suite passes 9/9.
- Current-source full Debug, Shipping 5/5, Windows Vulkan 15/15 and both
  DX12 cooked series pass; all 14 tick120 payloads match review candidates.
  Golden human review remains open.
  Failed runs retained. No threshold weakening, commit or push.

### 2026-09-26 - GFX26 scheduling blocker resolved

- Exact pipeline counts and necessary relative order replace brittle indices;
  existing graph dependency and retention assertions remain.
- Related targets rebuilt; focused suite and Architecture pass. Main admission,
  linear-depth/reactive wiring and final visual/Shipping gates remain pending.
- Prior failures preserved. No Golden, tolerance, commit or push changes.

### 2026-09-26 - GFX26 graph producer blocked checkpoint

- Added sealed-draw graph MRT producer, submission retention and independent
  raw receipt. It compiles, but is not yet called by the main composition.
- After two repairs, focused test remains 2/3: candidate execution checks pass;
  two old absolute pipeline-position assertions fail with new graph ordering.
- Stopped per agreed rule; retained all failure evidence. Architecture passes
  independently, not a full/runtime qualification. No commit/push or promotion.

### 2026-09-26 - GFX26 temporal primitive verification

- Verified frame ABI, pipeline entry isolation, additive zero-alpha counting
  and exact half-float contribution behavior on DX12/Vulkan indexed draws.
- Added all-entry shader compilation across enabled backends; focused native
  and full Debug/Architecture pass with same-source immutable receipts.
- Main composition/admission, cooked visual review and Shipping remain open.
  No Golden/threshold changes, commit, push or GFX26 completion promotion.

### 2026-09-26 - GFX26 mesh history admission prerequisite

- Presented transform history now includes exact selected mesh content identity
  and deformation mode in both RenderScene and renderer caches.
- Mesh/fallback/content changes reject old shape history; unpresented frames
  cannot advance it. Unrelated resource changes keep history valid.
- Focused and full Debug/Architecture gates passed. Real transparent temporal
  attachments and visual qualification remain pending; no completion promotion.

### 2026-09-26 - GFX26 Forward flicker root cause and regression

- Fixed 12 omitted material extension fields in constant-buffer reconstruction;
  shared full copy replaces three incomplete handwritten mappings.
- Native DX12/Vulkan probes compare all shader-declared fields and reject an
  intentionally omitted field. FXC-compatible implementation retains ABI.
- Restored full-feature cooked 1280x720 series show zero static-panel temporal
  MAE on both raster paths. Full Debug and Architecture passed; no Golden,
  Shipping/performance or complete GFX26 claim. No commit/push.

### 2026-09-26 - GFX26 pixel guard and cooked scenario boundary

- Production UV selection now has native candidate/base/both-rejected and
  fractional-mip coverage. DX11 include regression fixed; full Debug passed.
- Added narrow GFX26 scenario target and strict Cooked host registration;
  moved renderer-backed diagnostics out of scenario code without weakening them.
- Captured and structurally validated two 1280x720 cooked seven-attachment
  series. Visual review exposed Forward-only static-panel flicker; disabled
  instancing does not remove it. No Golden or GFX26 completion claim.

### 2026-09-26 - gfx-24 / GFX26 conservative depth-pyramid integration

- Wired actual canonical R32 guard mips into both recipes and ThinTransmission.
- Fixed D32 Vulkan transfer aspect exposed by native graph readback; retained
  source-copy and graph provenance checks. Ultra uses exact pixel-center guards.
- Focused/native and full Debug gates passed; immutable receipts and commands
  recorded in feature_list.json. Both Development transparency scenes passed
  with zero critical diagnostics. No Cooked-only/Golden/Shipping completion.
- Next: explicit rejected-pixel matrix, temporal producers and large cooked
  series; all protected files preserved, no commit or push.

### 2026-08-22 鈥?harness-001 鈥?principle-aligned repository harness

- Decision: retain the reference package's root-level discoverability, but
  move RenderVerseX-specific detail into `Docs/agent-harness.md` so
  `AGENTS.md` remains a router.
- Decision: keep product truth in the existing capability Manifest, CMake
  inventory, Presets, and Build Truth evidence; the new feature list controls
  only current agent work.
- Decision: separate read-only preflight from verified bootstrap, delegate the
  latter to `Scripts/run_required_suite.ps1`, and persist only a small immutable
  receipt rather than copying Build Truth output into the ledger.
- Outcome: product-source and mutable control-plane fingerprints are separate;
  updating the ledger no longer invalidates the receipt it records. Preset,
  build-tree, report, JUnit, commit, and digest mismatches fail closed.
- Verification: `RVXValidationArchitecture` built successfully and the
  fail-closed `lane.architecture` suite passed 57/57. Durable evidence is
  `.agent-harness/receipts/Architecture.48b4d4672f3e4a88b11f6c8b7853fd7b.json`;
  raw report and JUnit artifacts remain under the build tree.
- Hygiene: JSON Schema/state validation, PowerShell parsing, preflight, and
  unstaged/staged diff checks passed. Bash syntax execution was optional and
  skipped because this Windows sandbox could not start its WSL-only
  `bash.exe`; the reason is recorded in the feature.
- Next use: create one bounded feature only for non-trivial, delegated, or
  cross-session work; keep product capability truth in its existing contracts.

### 2026-08-24 鈥?gfx-11 鈥?real temporal anti-aliasing

- Decision: keep one fail-closed AA mode and advance both renderer and TAA
  history only after the exact accepted frame is presented.
- Outcome: added deterministic Halton jitter, velocity/depth/reactive-mask
  reprojection, YCoCg neighborhood clamping, sharpening, persistent color/depth
  history, immutable per-submit constants, and the backend-neutral
  `temporal-aa` Sample.
- Verification: Windows Build Truth passed Architecture 60/60, Unit 1695/1695,
  Integration 695/695, and DX12 Native 59/59. GFX11 and GFX10 DX12/Vulkan
  Forward+/Deferred matrices passed 12/12 each, PR Smoke passed 3/3, and
  Shipping passed 5/5.
- Evidence: `.agent-harness/receipts/Architecture.18815a5fbce44047aced3455515011da.json`
  binds commit `fb609f50` and the current product digest.
- Follow-up: GFX12 should implement physical exposure and pre-exposure. Real
  assets under `assets/` remain optional local/Nightly qualification inputs.

### 2026-10-30 GI component diagnosis

Six EV3 fixed-camera diagnostic captures isolate sparse/blotchy GI and bright indirect specular. LUT consumption discrepancy needs independent regression; formula unchanged. Current Debug 65/2184/776/86 and final Architecture 65 passed (receipts in gfx-24 evidence). Visual quality remains unacceptable; next step is independent LUT and sampling diagnosis. No commit/push or qualification promotion.

### 2026-10-30 LUT correction and GI convergence iteration

Corrected base/coat LUT basis after independent integration failure. Added progressive primary sampling with independently permuted later bounces and GI-only unclipped stochastic history; rejection remains tested. Final native 2560x1440 beauty plus 720p diagnostic endpoints are clean, but room darkness and environment reflection leakage remain unacceptable. Full Debug 65/2184/776/86 and final Architecture passed; exact receipts in gfx-24. No tolerance widening, Golden, performance/Shipping/remote claim or commit/push. Next: reflection visibility and GI light sampling/HDR energy.

### 2026-10-30 SSR visibility audit

Kept confirmed-hit distance invariance with guards; roughness coverage removal failed visual review at 1440p and was reverted. Focused 18 and full Debug 65/2184/776/86 plus Verify pass. Visual improvement limited. RT reflection hit shader is material-response-only; next work must implement incident-lit transport and closed-room radiometry before room use. Source/receipt identities in gfx-24; no commit/push or qualification promotion.

### 2026-10-31 incident-lit room reflection

Added opt-in environment/emissive selected-lobe scene transport sharing GI visibility/material paths; exact combined baseline replacement and material-ID-guided filtering. GPU dark-room/environment/emissive/composite cases and material-edge tests pass. Rejected the noisy motion-only long-history candidate; frozen canonical camera/scene/IBL proof stabilizes bounded progressive accumulation. Native 1440p EV3 control shows corrected wood/indoor reflection; EV1 is a separate display candidate, default unchanged. Final Debug 65/2184/776/87 and Verify pass; receipts and binary-bound captures recorded in gfx-24. No commit/push, Golden, Shipping/performance/remote or general dynamic-scene claim.

### 2026-11-06 4K capture investigation

Production unchanged. Requested3840x2160 became swapchain3840x2130; strict capture validation rejected it. Native diagnostics clean, no image produced. Recorded failure and next resolution-safe capture work in gfx-24. No new visual improvement or 4K qualification claim.

### 2026-11-06 denoising/detail experiment

Fine-only spatial candidate passed focused runtime checks but failed visual review; ceiling local display variation nearly doubled. Reverted candidate, rebuilt restored executables, refreshed Architecture receipt. No new retained renderer change. Next reduce source sampling variance before weakening denoising.

### 2026-11-06 progressive reflection proposal

Reused shared Sobol2D proposal for primary rough reflections; retained independent later-bounce permutations. Focused GPU tests, 1440p capture, full Debug and Verify passed. Single-image energy stable, large variance improvement unproven. Environment importance sampling/MIS remains next. No commit/push.

- 2026-11-06T15:47:10.570517+00:00: User authorized renderer refactor stage 1 under active gfx-24: concrete adapter wiring/readiness/receipt ownership moves to Composition; no PipelineCache/shader/algorithm changes. Existing GI/4K follow-up retained; disjoint workers and focused/full verification registered.

### 2026-11-07 composition wiring refactor stage 1

Moved concrete adapter construction/wiring and readiness/pass-chain/receipt aggregation to the existing composition; preserved submission/presentation/history behavior. Added focused behavioral regressions and recursive ownership guards. Corrected two relocated source assertions without removing their ordering checks; focused, complete Debug/DX12 and final Verify passed. Immutable receipts and exact evidence recorded in gfx-24; PipelineCache infrastructure split remains the next planned batch, with earlier GI/4K work retained. No commit/push.

- 2026-11-06T16:16:56.322879+00:00: Continued the full approved responsibility refactor after user status clarification; stage-1 completion is not whole-plan completion. Registered disjoint pipeline/scene/guard ownership and focused/full verification; prior GI/4K work retained.

- Checkpoint 2: fixed UI push-stage hash drift, relocated lighting/reflection assertions and updated RHI holder inventory. Focused regression and Architecture passed; subsequent implementation in progress.

- 2026-11-21T05:55:48.415777+00:00: Renderer responsibility refactor verified through Windows Debug, native DX12 and cooked-only Shipping; see gfx-24 receipts. Shared pipeline facade preserves caller entries; compatibility constructors live in Composition. Resume the separate GI/4K work.

- 2026-11-21T13:53:37.278883+00:00: Environment MIS for the authored room is verified as an opt-in cook. Four paired seeds show window RMS -1.58%, floor RMS +0.44%, with nearly flat brightness. Default and opt-in seeded replays match corresponding references byte-for-byte. Debug/DX12 and Architecture receipts are registered under gfx-24.

- 2026-11-22T11:20:22.624818+00:00: DX12 submitted-but-unpresented recovery exits cleanly. Exact 25-instance desktop A/B validated 360 timing rows; PBR High differs on 254692 pixels and Stress did not qualify. Addressed separate 0x0 source-surface shutdown. User paused before final native minimize replay and full Debug closure.

- 2026-11-28T15:33:38.597083+00:00: Real desktop minimize recovery and complete Windows Debug/DX12 + Architecture passed. Isolated per-batch GPU depth descriptor ordering restores pixel-exact High PBR in the paired capture. See gfx-24 and session handoff.

- 2026-11-29T09:42:20.832728+00:00: Production GPU-driven depth binds after every batch pipeline. Two-path, two-PSO regression red then green. DX12 High PBR hero tick 120 matched Direct byte-for-byte (0/921600). Windows Debug/DX12 and Architecture passed on 406f3430872e. Auto retained.

- 2026-12-01 M0: gfx-24 reference/presentation focused runs passed (183 and 27 cases). Decorated native 4K capture reproduced 3840x2130. Explicit undecorated window recovered a 3840x2160 DX12 surface and full-size P6 at tick 360 with GI and native validation. Baseline audit and original references are in build/M0-recovery-20261201. gfx-24 remains active.

- 2026-12-02 M0: 71/74 required evidence checks pass. Final Windows Debug/DX12 3140/3140, Shipping 5/5, hardware RT 3/3, native 4K, same-frame GI/SSR and PBR parity passed. Three historical room image comparisons remain unmatched. Golden manifest and fixed-driver qualification require separate inputs/review. gfx-24 blocked; see session-handoff.md and the recovery index.

- 2026-12-02: New cooked service-bay scene passed Deferred and Forward+ hero captures, Deferred detail, registration compatibility and Architecture 136f7f93ca6b419fa26b8c40d82600bf. Native desktop package publication now inherits Assets ACL. Existing M0 historical controls remain open.

- 2026-12-02: Bistro reached full residency and native Deferred presentation after DX12 sampler table reuse and sky depth boundary corrections; 7/7 focused tests and Architecture de7b8aba4ac94e778621f874ad5bc735 passed. Paused at user request after same-frame hero verification. See session-handoff.md.

- 2026-12-12: Bistro native DX12 hero Forward+ and Deferred overview/interior passed at tick 120. Reproduced the street-wide 300 s deadline failure and measured a 312 s interval inside the longer successful replay. Added an explicit capture-runner timeout override and launch record. Focused frame-wait tests 7/7.

- 2026-12-12: User chose 2560x1440 for new scene tests. Verified host and both script defaults, 106 CLI tests, native DX12 P6 and Architecture. Existing reference dimensions remain explicit.
- 2026-12-12: Curated Bistro, Northline and the unchanged authored room. Removed duplicate car showcases while retaining shared staging inputs. Focused 27/27, Architecture 2666aeb494544d6e983213b155696a07, six QHD static captures. Walkthrough stopped at zero framebuffer extent before the switch. Further implementation paused for design review.
- 2026-12-12: Resumed gfx-24. Added the four-scene launcher, CC0 Pine Forest assets in Rainfall Gorge, BC5 fixes, feature and history work, and Vulkan validation and timing. Northline replay and both QHD profiles on both backends passed native checks. See ledger receipts 9b538bddc42140bab0d8d95763338134 and cbe436a879804b7d814b6bcf02fafc46. Room timing missed 60 FPS. MIS remains optional, Direct and Golden policy unchanged.
- 2026-12-12: Corrected the long-tour frame budget and revised the final camera turn after seeing the creek boundary. Verified the new shore shot and the downstream end shot at tick 3600. Final Build Truth 82aac57f45aa40a981e29c87fc27ec44 and Architecture ecfb36f926d84d928c94756dc99d6c6d share digest bb8cfbdfc40e. Keep gfx-24 active for quality, performance and qualification work.
- 2026-12-12: Continued gfx-24 on DX12 first. Matched nine-frame windows narrowed Bistro flashes to glass and stationary coverage. Fixed wind binding selection and HDR fog transient reuse. Ordered Deferred batches matched the Bistro hero pixels but the first timed pair gave no frame benefit. Keep Auto unchanged and preserve the new lifetime regressions for integration.
- 2026-12-12: Shared immutable draw objects, scoped velocity and transparent material reuse, and separated submitted raster statistics from presented counters. Resolved lifetime, fallback and ownership inventory findings. Architecture f1b791015305400ebb3f4663364f7d26 and full Debug 53dd1dbef001495aa9944099992bae4d share e1f920067a39. Continue scene and performance work in gfx-24.
- 2026-12-13: gfx-24. Verified paired GI, SSR and GTAO work, added per-worker observations and failure-preserving timing diagnostics. Keep Auto and thread priority unchanged. Bistro retained a second GPU scene set in one run. Release focused tests passed 1439/1439. Fixed launcher catalog staging and verified Architecture 9f8e3f16eaef488b916ca4cb4f4161a7. Integrated Debug, native, Shipping and performance qualification remain open.
- 2026-12-19: gfx-24. Bistro DX12 QHD Direct 19.28 to 31.70 FPS, P95 66.54 to 42.43 ms across 1,200 intervals per version. Twenty images matched. Keep Auto and Golden policy. Normal dedicated-thread priority for explicit Windows DX12 Realtime followed four balanced trials. Integrated Architecture, Debug Build Truth and Shipping share a372c8ac6be7. Further CPU work remains.
- 2026-12-19: gfx-24 paused at user request. Release DX12 QHD Direct E9C1F54838BA matched 20 Bistro frames. Street met all four budgets at 70.43 FPS. Hero improved from 31.70 to 62.54 FPS but missed P95 in three runs. Tour averaged 37.24 FPS. Keep Auto and Golden unchanged. Release Architecture 121116ed82fd4f7cb8c28f87f41d1105 passed after recording both cache owners. Full-scene timing remains open.
- 2026-12-19: gfx-24. Opened the requested interactive Bistro QHD preview using Release 64E2C733FC with live bookmark navigation. Finite Hero matched the prior host. Release Architecture 602c5fa4d21b4163a1bbd4af4498921b and 120 sample CLI tests passed. Performance work remains paused.
- 2026-12-19: gfx-24 live Bistro 651CAA3DDE18. Fixed camera and mouse activation before readiness and bounded interactive publication. Native Hero matched, both live probes reached readiness, actual window showed moving street views. Sample CLI 120 passed. Release Architecture 596feb1da9f54e3cb20164850453556b passed. No broader performance work resumed.

- 2026-12-19. gfx-24 paused by user. Bistro 4F8CC475C148, DX12 Release Direct 1440p. All 12 overlapped motion trials and 8 fixed trials passed, 74.52 FPS and P95 15.10 ms across 4,640 moving samples. 47 images matched and three other scene controls passed. Release Architecture 17e968e5aa354c8aba2e222515393f19 and Build Truth 68e7d8dbb81545388bc3176d8e8f794a share 184dee6380b4. No Auto submission or Golden change.

- 2026-12-19. gfx-24 remains active and paused. Local renderer checkpoint 15add433e074, separate review 61a2c427040d. Release Architecture 89ee4b8d0db24a29b36998415ba7853d passed in an isolated checkout. Earlier Build Truth and DX12 results remain tied to the earlier source.

- 2026-12-20. gfx-24 resumed. A–F snapshot 851b539f2b88, re-linked host 462DF97C30F2. Keep Direct and the existing preparation policy. Serial still misses one trial. F3 early-destroy intent reproduced in isolation. G1 and N1 remain experiments. Both master checks rejected committed line endings. Tracking-only receipts 9566af3a873b and fa6ae006cb1e are supplemental. See ../ArchitectureReview/RenderVerseX-MasterPlan-Progress.md. No new commit or push.

- 2026-12-20. gfx-24. The authorized LF-only commit baa3afe5 cleared branch hygiene. Verified the pre-change worktree ddf061acd928 against master with accept20-arch, accept20-release2, accept20-debug, accept20-rt and reconfigured accept20-shipping2. Rejected the stale Shipping pair from the previous configuration. Release 367bcf631556 reproduced all 64 exact image pairs. See build/RenderAcceptance1220/accepted.json. The next work is B-stage correctness.

- 2026-12-20. B accepted on baa3afe5 + 7dd8f66fd747. Closed F3 queue and acquire lifetime, R02/R05/R07/R09/R14 and Shipping revision guards. Owner inventory corrected. All b20-proven gates, explicit Vulkan checks and 64 same-backend replay pairs passed. See build/RenderAcceptance1220/B-acceptance.json. The diagnostic OOM and loss paths are controlled injection only. No commit or push.

- 2026-12-20. C on 60bc7fc2 passed the c20-proven master gates and byte replay. C1 removes redundant pipeline lookup copies. C2 reuses only empty rigid CPU staging with a per-owner cap. Retain for measured allocation pressure, no broad frame-rate claim. See build/RenderAcceptance1220/C-acceptance.json and the matched studies. Policy unchanged.

- 2026-12-20. C4 on 99e8bb3e9ba5 passed c4-proven and all replay pairs. Recycle one immutable rigid projection only after the last strong release. Keep Direct and Auto policies. C3 below threshold. N1 isolated 211 GBuffer gains did not improve ordinary tails consistently. See build/RenderAcceptance1220/C4-acceptance.json and c4-matched.json.

- 2026-12-20. A2/D1 09ed8a63669a, Architecture 234f21fbba8f. Closed stale default Vulkan input, readiness identity, DX11 probe compilation and actual array bindings. Keep the SSR empty-footprint experiment opt-in due to the measured ordinary Bistro P95 guard. Compare Vulkan to the re-cooked C4 fixture only. No new commit or push.

- 2026-12-20. G1 v2 on a82ee17d141d, host 8a86a290ce45. Controlled single-lamp RawDiffuse produced 224 verified observations. Only moved-light means exceeded the 5% bound. Keep the 8.37% error and all startup, deployment, pre-roll and zero-extent failures. See build/RenderAcceptance1220/g1-physics16.json. Continue with a separate solid-angle sampler. No default changes.

- 2026-12-20. G1 opt-in candidate 18d100d2896c, host 4a32d6edf02c. All 224 same-root 16-seed pairs passed g1-compare-main and the new estimator met the optical bound. Legacy moved-light bias 8.37%, cone 0.20%. Keep separate location-drift and historical rejection evidence. Four blind seeds, isolated time and step runs and final qualification remain separate.

- 2026-12-20. gfx-24 paused at user request, queue stopped. Snapshot b0a786b8fb39 on baa3afe5. Architecture c363546e279a43328b1fe8a83d2ed905, Release 0c982049836945a0a17309c4c871f9ea and already-running Debug d3173125aabf4027af092e8f208d1da3 verified. See build/RenderAcceptance1220/paused-20261220.json. Await user before g1-proven-rt. No new commit or push.

- 2026-12-21. gfx-24 paused by request after G1 and C5. Current 21b077b2fd2c on baa3afe5, x64 SSE2 rigid matrix checks and scalar fallback. Architecture 57ddc72dfaca4e9d8a16479a965a2b16, Release ce263f54f7c54315ab2b750c8cabf89d, Debug f0c31ca40274480c8d90b04b98890643, DXR 92440cabadbe46088ccbb983526e6575 and Shipping da6bf02fd57e4d64968154081841a57c verified. Two interrupted series retained. See build/RenderAcceptance1220/paused-20261221-c5.json and ../ArchitectureReview/RenderVerseX-MasterPlan-Results.html. No new commit or push.

- 2026-12-22. gfx-24 F1 review and module split through 4e5c0f2548e8. See ArchitectureReview/F1ReleaseReview.md. Architecture 8aa2756c70a44c30acdbb6d65a94a65a on local product c77ea86b143c and focused Release and Debug checks verified. Preserve the two interrupted C5 runs and two unexplained G1 room gaps. Default policies unchanged. The wider plan remains active.

- 2026-12-24. gfx-24 F1.1 B+ and C6 measurement on 4860a5fd plus c39f93bbf773. Frame-tagged DX12 incidents, opt-in handoff timing, UTF-8 source identity and matched tail analysis. Build Truth 1cd51019fa454beea7c7b21a67e466e4 and Architecture 886078ff5f3d4e69aee2461c1a44c577. Keep the two distinct long frames and target camera-change recording next. See ArchitectureReview/F11.md. No commit or push.

- 2026-12-24. gfx-24 C6 closed without promotion. D2 and G1.5 preserve prior defaults. Ideal G2 near-wall model reached a sampled 4.79% worst lit error at 0.25 m. Next validate real visibility. See ArchitectureReview/C6D2.md and build/C6D2. Architecture 1b7c0d6ef9514c99943b335b05131359 on ac44c6a52981. No commit or push.

- 2026-12-25. gfx-24 G2.1 hardware near-wall prototype passed. G2.2 sparse moment estimates rejected. G2.3 reduced sampling retained only as a patch experiment. See ArchitectureReview/G21.md and g21-* evidence on c28061870bc4. No runtime defaults, commits or pushes changed.

- 2026-12-25. gfx-24 G2.3 extended, G2.4 temporal prototype and GPU reduction comparison on 01a7fc7586f3. See ArchitectureReview/G24.md and g24-* evidence. Retain static fallback during motion and keep rendering defaults. Next isolate asynchronous RenderGraph ownership. No commit or push.

- 2026-12-25. gfx-24 G2.5 integrated a resident DXR patch with RenderGraph. Keep it opt-in. See ArchitectureReview/G25.md, g25-* on 2581ade1d024 and build/G25/parity3. Northline identity varies despite pixel parity. Next measure anchor-only early completion. No commit or push.

- 2026-12-25. gfx-24 G2.6 adaptive and compacted resident probe updates measured on DX12. Guarded overlap is the next camera candidate, dense regressions remain. G2.7 offline Hero coverage checked. See ArchitectureReview/G26.md and g26-* on 2bf4df4e1767. Rendering defaults unchanged. No commit or push.

- 2026-12-25. gfx-24 G2.7 isolated Hero camera and shadow-only plane tested. Keep stock defaults due to presentation bias. Next test temporal handling of the residual. See ArchitectureReview/G27.md and g27-* evidence on 16963589ce19. No commit or push.

- 2026-12-25. gfx-24 G2.7.1 isolated temporal fix passed matched Hero, motion, cut and partition checks. G2.8 Bay raster key response established. See ArchitectureReview/G271.md and g271-* on babf6d1ba0ec. No promotion, commit or push.

- 2026-12-25. gfx-24 G2.8 Bay RGB reference and two-pose cache verified in opt-in host. Fixed shared cross-queue reader ordering after failing regression. Stock four-scene pixels matched. See ArchitectureReview/G28.md and g28-* on b25d3f2519e9. No default GI, commit or push.

- 2026-12-25. gfx-24 Reviewed and checkpointed F1.1 through G2.8 in 11 local module commits ending at 2ed3b391. Hardened graph abort handling, probe upload and opaque-only material qualification. Gates g291-pre-* and close-* cover the updated worktree. Next update the plan and validate expanded receivers. No push.

- 2026-12-25. gfx-24 G2.9.1 local checkpoints d7b43443, c02b4897, ba28dbc7. Isolated 2K DX12 static Bay accepted on wall and floor (16x16) and seam (32x8). Rejected the seam square and guard layouts. See ArchitectureReview/G291.md and g291-results for 54 captures. Hardware and full Release checks passed at 0c47be8435aa. No push or default GI change.

- 2026-12-25. gfx-24 G2.9.2. Fixed overlapping TLAS input uploads in 456fb1e4. Actual ECS cart, visibility and occluded-area recovery in 5d983565 / 2fb8d703 / 45edc05f. Two consecutive stable build observations reduced updates 70 to 24, with one additional ready tick. Retained the stationary baseline, failed runs and corrected controls. Windows hardware and Release receipts are bound to 4ef5db37b0d8. No push.

- 2026-12-25. gfx-24 G2.9.3. Three local Bay material commits e7b9cf6d through b8ee65ba. 24 DX12 runs and 12 controlled segments per frame. No natural thin hit on either sampled receiver, only the separate opacity sensitivity control changed any energy. Retain default renderer. Hardware suites verified at edfaec1f1765, no push.

- 2026-12-25. gfx-24 G2.9.4. Swept segment risk excluded whole blocks on both trajectories. The input-checked exact-pose trial kept the completed A field and recovered at tick 97 vs 106. Final eight pairs were faster for three GPU intervals. Verified G1 fallbacks and one-ULP rejection, no production promotion. Local commits 2274d472 to 79c6928b, no push.

- 2026-12-25. gfx-24 G2.9.5 and G2.10. Local commits c8b0be05 through a3e356f2. All 32 logged benchmark runs passed per-run thresholds, with four individual intervals over 16.67 ms. A shorter GPU window did not consistently improve complete frame throughput. Keep GI opt-in lab only. Native and image controls recorded, no push.
