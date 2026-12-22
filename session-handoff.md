<!-- harness-handoff: gfx-24 -->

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
