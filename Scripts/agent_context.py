"""Identify repository text that coding tools can load as instructions."""
from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path, PurePosixPath

ENTRY_NAMES = {
    "agents.md", "agents.override.md", "claude.md", "gemini.md", "skill.md",
    ".cursorrules", ".windsurfrules", "copilot-instructions.md",
}
RULE_ROOTS = {
    ".agents/skills", ".codex/skills", ".claude/skills", ".claude/rules",
    ".claude/commands", ".cursor/rules", ".cursor/skills", ".cursor/commands",
    ".github/skills", ".github/instructions", ".github/agents", ".github/prompts",
    ".windsurf/rules", ".codex/agents",
}
INVOCATION = re.compile(
    r"(?im)^\s*(?:>\s*)?(?:\*\*)?for (?:agentic workers|claude|codex|agents)\s*:"
    r"|(?:required sub-skill|superpowers:(?:subagent-driven-development|executing-plans))",
)


def instruction_path(path: str) -> bool:
    name = PurePosixPath(path.lower())
    return (name.name in ENTRY_NAMES or name.name.endswith((".instructions.md", ".mdc"))
            or any(f"/{part}/" in f"/{name}/" for part in RULE_ROOTS))


def files(root: Path) -> list[str]:
    listing = subprocess.check_output(
        ["git", "ls-files", "-co", "--exclude-standard", "-z"], cwd=root
    ).decode("utf-8")
    return sorted({name for name in listing.split("\0") if name and (root / name).is_file()})


def local_only_entries(root: Path, versioned: list[str]) -> list[str]:
    """Audit ignored instruction files locally, without adding user state to CI."""
    known = set(versioned)
    extra = []
    excluded = {".git", "build", "out", "vcpkg_installed", "node_modules", ".codex-validation",
                ".claude/worktrees", "assets/models", "assets/textures", "ShaderCache"}

    def report_error(error):
        raise error

    for base, children, names in os.walk(root, onerror=report_error):
        parent = Path(base)
        children[:] = [name for name in children
                       if name not in excluded
                       and (parent / name).relative_to(root).as_posix() not in excluded
                       and not (parent / name).is_symlink()
                       and not (parent / name / ".git").exists()]
        for name in names:
            relative = (parent / name).relative_to(root).as_posix()
            if relative not in known and instruction_path(relative):
                extra.append(relative)
    return sorted(extra)


def violations(root: Path, names: list[str], budget: int) -> list[str]:
    issues = []
    entry = root / "AGENTS.md"
    if entry.is_symlink() or (entry.exists() and not entry.is_file()):
        issues.append("AGENTS.md must be a regular file if present")
    elif entry.is_file():
        content = entry.read_text(encoding="utf-8")
        if not content.strip() or len(content.encode("utf-8")) > budget:
            issues.append(f"AGENTS.md must fit the evaluated {budget}-byte LF budget")
    for name in names:
        if instruction_path(name) and name != "AGENTS.md":
            issues.append(f"unevaluated instruction entry {name}")
        if name.lower().endswith(".md") and INVOCATION.search(
                (root / name).read_text(encoding="utf-8-sig")):
            issues.append(f"embedded agent invocation in {name}")
    return issues
