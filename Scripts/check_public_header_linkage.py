#!/usr/bin/env python3
"""Check public header guards, include paths, and PUBLIC/INTERFACE links."""
from __future__ import annotations
import argparse
from collections import Counter
import json
import re
from pathlib import PurePosixPath, PureWindowsPath

from architecture_gate_common import GateInputError, resolve_repo_root, run_gate
from module_policy import (
    SOURCE_ROOTS_BY_DOMAIN,
    add_policy_arguments,
    load_policy,
    resolve_public_target_reference,
)

INCLUDE_RE = re.compile(r'^[^\S\n]*(?:#|%:)[^\S\n]*include[^\S\n]*(?:"([^"\n]+)"|<([^>\n]+)>)')
PRAGMA_ONCE_RE = re.compile(r"\A\s*(?:#|%:)[^\S\n]*pragma[^\S\n]+once[^\S\n]*(?:\n|\Z)")
PHYSICAL_ROOTS = {
    tuple(part.casefold() for part in parts) for parts in SOURCE_ROOTS_BY_DOMAIN.values()
}
IMPLICIT_ENUM = re.compile(r'\benum\s+(?:(?:class|struct)\s+)?(\w+)\s*\{')
STRING_LITERAL = re.compile(r'''"(?:\\[^\n]|[^"\\\n])*"|'(?:\\[^\n]|[^'\\\n])*' ''', re.VERBOSE)

# Preserve ordinary string and header-name tokens while blanking comments and
# multiline raw strings. This keeps commented directives and string contents
# out of the scan, without altering line boundaries.
INLINE_COMMENT = re.compile(r"/\*[^\n]*?\*/")
DIRECTIVE_SPACE = r"(?:[^\S\n]|/\*[^\n]*?\*/)*"
NON_DIRECTIVE_TEXT = re.compile(
    r'(?P<comment>/\*.*?\*/|//[^\n]*)'
    r'|(?P<raw>R"(?P<delimiter>[^()\\\s]{0,16})\(.*?\)(?P=delimiter)")'
    r'|"(?:\\[^\n]|[^"\\\n])*"'
    r"|'(?:\\[^\n]|[^'\\\n])*'"
    rf'|(?P<angle_prefix>(?:#|%:){DIRECTIVE_SPACE}include{DIRECTIVE_SPACE})(?P<angle><[^>\n]+>)',
    re.DOTALL,
)


def directive_source(text: str) -> tuple[str, list[int]]:
    """Return spliced source and the original number of each resulting line."""
    def blank(match: re.Match[str]) -> str:
        if match.group("comment") is not None or match.group("raw") is not None:
            return "".join("\n" if char == "\n" else " " for char in match.group())
        if match.group("angle") is not None:
            return INLINE_COMMENT.sub(" ", match.group("angle_prefix")) + match.group("angle")
        return match.group()

    # Preprocessing joins continued lines before recognizing directives.
    joined_lines = []
    line_numbers = []
    continued = []
    lines = text.split("\n")
    for line_number, line in enumerate(lines, 1):
        if not continued:
            line_numbers.append(line_number)
        if line.endswith("\\") and line_number < len(lines):
            continued.append(line[:-1])
        else:
            joined_lines.append("".join(continued) + line)
            continued.clear()
    return NON_DIRECTIVE_TEXT.sub(blank, "\n".join(joined_lines)), line_numbers


def public_include_path_error(include: str) -> str | None:
    windows_path = PureWindowsPath(include)
    if windows_path.anchor:
        return "absolute, rooted, or drive-relative path"
    if "\\" in include:
        return "use forward slashes in include paths"
    parts = PurePosixPath(include).parts
    if ".." in parts:
        return "parent directory traversal"
    if tuple(part.casefold() for part in parts[:2]) in PHYSICAL_ROOTS:
        return "use the public include prefix instead of a physical Source path"
    return None

def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=".", help="Repository root.")
    add_policy_arguments(parser)
    return parser.parse_args()

def main() -> int:
    args = parse_args()
    policy = load_policy(resolve_repo_root(args.root), args)
    try:
        legacy = json.loads((policy.root / "Scripts/public_enum_exceptions.json").read_bytes())
    except (OSError, ValueError) as error:
        raise GateInputError(f"invalid public enum exception file: {error}") from error
    if not isinstance(legacy, dict) or not all(
        isinstance(names, list) and names and all(isinstance(n, str) and n for n in names)
        for names in legacy.values()
    ):
        raise GateInputError("expected a map of header paths to nonempty enum name arrays")
    public_edges: dict[str, set[str]] = {module: {module} for module in policy.modules}
    findings: list[str] = []
    for target in policy.targets:
        if target.infrastructure or not target.module:
            continue
        for value in target.interface_link_libraries:
            destination, unknown = resolve_public_target_reference(policy, value)
            findings.extend(f"{target.name}: unknown PUBLIC/INTERFACE project dependency {name}" for name in unknown)
            if destination:
                public_edges[target.module].add(destination)
    active_modules = policy.active_module_ids()
    source_modules = {
        module.id for module in policy.modules.values()
        if module.domain in SOURCE_ROOTS_BY_DOMAIN and not module.deferred
    }
    include_count = 0
    for source, path in policy.public_header_files(active_modules | source_modules):
        text, line_numbers = directive_source(path.read_text(encoding="utf-8-sig"))
        relative_path = path.relative_to(policy.root)
        if source in source_modules:
            # Compare by file and declaration count so a repeated nested name cannot
            # inherit another enum's exemption. Do not force ABI edits on old APIs.
            allowed = Counter(legacy.pop(relative_path.as_posix(), []))
            implicit = Counter(IMPLICIT_ENUM.findall(STRING_LITERAL.sub(" ", text)))
            for name in sorted(implicit - allowed):
                findings.append(f"{relative_path}: enum {name} needs an explicit underlying type")
            for name in sorted(allowed - implicit):
                findings.append(f"{relative_path}: remove stale enum exception {name}")
        if (source in source_modules and path.suffix.lower() in {".h", ".hh", ".hpp", ".hxx"}
                and PRAGMA_ONCE_RE.match(text) is None):
            findings.append(f"{relative_path}: public header must start with #pragma once")
        for line_number, line in zip(line_numbers, text.split("\n"), strict=True):
            match = INCLUDE_RE.match(line)
            if not match:
                continue
            include = match.group(1) or match.group(2)
            if source in source_modules:
                error = public_include_path_error(include)
                if error is not None:
                    findings.append(f"{relative_path}:{line_number}: invalid public include {include}: {error}")
                    continue
            if source not in active_modules:
                continue
            include = include.replace("\\", "/")
            parts = PurePosixPath(include).parts
            destination = policy.module_for_prefix(parts[0]) if parts else None
            if destination is None:
                continue
            include_count += 1
            if destination not in public_edges[source]:
                findings.append(f"{path.relative_to(policy.root)}:{line_number}: public include {source}->{destination} lacks PUBLIC/INTERFACE link: {include}")
    for stale in sorted(legacy):
        findings.append(f"{stale}: enum exception refers to a missing public header")
    print(f"Scanned {include_count} public project include directives.")
    if findings:
        print("Public header linkage violations:")
        for finding in findings[:100]:
            print("  " + finding)
        return 1
    print("Public header linkage passed.")
    return 0

if __name__ == "__main__":
    raise SystemExit(run_gate(main))
