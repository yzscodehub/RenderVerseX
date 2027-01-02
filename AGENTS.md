# RenderVerseX

Real-time renderer for Windows and DX12, C++20. Goals: Docs/architecture/goals.md.

Preserve unrelated work. Ask before destructive actions or publishing. State what remains unverified.

## Commands

Set `VCPKG_ROOT` first.

- Full check before every commit: `python Tools/rvx.py check`
- Parts of it: `python Tools/rvx.py build`, `test`, `capture [id]`, `lint [--fix] [--tidy]`
- One test: `ctest --preset win_x64_release_unit -R <name> --output-on-failure`
- Checks without a build: `python Scripts/check_engine_capability_contract.py`

## Boundaries

- Render never includes Scene or ECS headers. Data crosses through RenderContracts.
- Engine, Scene, ECS and Render must not name optional modules. See Docs/architecture/modules.md.
- GPU work goes through RenderGraph. Only the RHI backends call native APIs.
- Shipping code reads cooked assets and never depends on Source/Developer.

## Rules

- Style, size limits, tests and commits: CONTRIBUTING.md.
- Design and status: Docs/README.md. Decisions: Docs/decisions/. Current work: Docs/roadmap.md.
- Docs are in Chinese. Code, comments and commit messages are in English.
- Work on `develop`, one feature per commit. Each commit builds. Experiments live in `lab/<topic>`.
- Removed modules and old documents are in the tag `archive/full-engine-2027-01`.
