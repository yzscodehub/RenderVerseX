"""Check the dependencies between modules.

    python Tools/modules.py --inventory <RVXModuleInventory-*.json>

The rules are in cmake/modules.json. A module may use the layers that its own
layer lists, and the modules named in its "also" entry. CMake writes the
inventory, which names every target with the libraries it links.
"""

import argparse
import json
import re
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {".h", ".hpp", ".inl", ".c", ".cpp"}
INCLUDE = re.compile(r'^\s*#\s*include\s+[<"]([^">]+)[">]')
TARGET_NAME = re.compile(r"[A-Za-z_][\w:]*")
# Render contracts cross threads, so they hold values only.
UNSAFE_MEMBER = re.compile(r"^\s+(?:const )?[\w:<>, ]*[\w>]\* ?\w+\s*(?:=\s*nullptr|\{\})?;"
                           r"|^\s+std::(?:function|span|string_view|unique_ptr|weak_ptr)\b.*[>\w] \w+\s*(?:=[^;]*|\{\})?;")


@dataclass
class Module:
    name: str
    path: Path
    layer: str
    prefixes: list[str]
    also: set[str]

    def public_headers(self) -> list[Path]:
        return [file for file in self.files() if file.is_relative_to(self.path / "Include") and file.suffix == ".h"]

    def files(self) -> list[Path]:
        return sorted(file for file in self.path.rglob("*") if file.suffix in SOURCES)


def load_rules(manifest: Path, root: Path) -> tuple[dict[str, Module], dict[str, set[str]]]:
    data = json.loads(manifest.read_text(encoding="utf-8"))
    layers = {name: set(uses) for name, uses in data["layers"].items()}
    modules = {}
    for entry in data["modules"]:
        name = entry["id"]
        modules[name] = Module(name, root / entry["path"], entry["layer"],
                               entry.get("prefixes", [name]), set(entry.get("also", [])))
    for module in modules.values():
        unknown = (module.also - modules.keys()) | ({module.layer} - layers.keys())
        if unknown:
            sys.exit(f"{module.name} names {', '.join(sorted(unknown))}, which does not exist")
    return modules, layers


def may_use(source: Module, target: Module, layers: dict[str, set[str]]) -> bool:
    return source is target or target.layer in layers[source.layer] or target.name in source.also


def includes(file: Path) -> list[tuple[int, str]]:
    lines = file.read_text(encoding="utf-8", errors="replace").splitlines()
    return [(number, match[1]) for number, line in enumerate(lines, 1) if (match := INCLUDE.match(line))]


def check_includes(modules: dict[str, Module], layers: dict[str, set[str]], root: Path) -> list[str]:
    owners = {prefix: module for module in modules.values() for prefix in module.prefixes}
    errors = []
    for module in modules.values():
        # Applications and tests may use everything.
        if layers[module.layer] >= layers.keys():
            continue
        for file in module.files():
            for line, value in includes(file):
                target = owners.get(value.split("/")[0])
                if target is None or may_use(module, target, layers):
                    continue
                if (module.path / "Private" / value).is_file() or (file.parent / value).is_file():
                    continue
                errors.append(f"{file.relative_to(root).as_posix()}:{line}: "
                              f"{module.name} ({module.layer}) must not use {target.name} ({target.layer})")
    return errors


@dataclass
class Target:
    name: str
    module: str
    links: set[str]
    public_links: set[str]


def load_targets(inventory: Path) -> dict[str, Target]:
    data = json.loads(inventory.read_text(encoding="utf-8"))["targets"]
    names = {alias: entry["name"] for entry in data for alias in (entry["name"], *entry["aliases"])}

    def resolve(values: list[str], public_only: bool) -> set[str]:
        kept = [value for value in values if not (public_only and "LINK_ONLY" in value)]
        return {names[word] for value in kept for word in TARGET_NAME.findall(value.replace("LINK_ONLY:", " "))
                if word in names}

    return {entry["name"]: Target(entry["name"], entry["module"],
                                  resolve(entry["linkLibraries"] + entry["interfaceLinkLibraries"], False),
                                  resolve(entry["interfaceLinkLibraries"], True))
            for entry in data}


def check_links(modules: dict[str, Module], layers: dict[str, set[str]], targets: dict[str, Target]) -> list[str]:
    errors = []
    for target in targets.values():
        source = modules.get(target.module)
        for name in sorted(target.links) if source else []:
            linked = modules.get(targets[name].module)
            if linked and not may_use(source, linked, layers):
                errors.append(f"{target.name}: {source.name} ({source.layer}) must not link "
                              f"{name} from {linked.name} ({linked.layer})")
    return errors


def check_public_headers(modules: dict[str, Module], targets: dict[str, Target], root: Path) -> list[str]:
    """A header can only include what its own target passes on to every user."""
    owners = {prefix: module for module in modules.values() for prefix in module.prefixes}
    errors = []
    for module in modules.values():
        reachable, queue = set(), [target.name for target in targets.values() if target.module == module.name]
        if not queue:
            continue
        while queue:
            name = queue.pop()
            if name not in reachable:
                reachable.add(name)
                queue.extend(targets[name].public_links)
        public = {targets[name].module for name in reachable}
        for header in module.public_headers():
            place = header.relative_to(root).as_posix()
            if "#pragma once" not in header.read_text(encoding="utf-8", errors="replace"):
                errors.append(f"{place}: has no #pragma once")
            for line, value in includes(header):
                target = owners.get(value.split("/")[0])
                if target and target.name not in public and not (header.parent / value).is_file():
                    errors.append(f"{place}:{line}: {module.name} must link {target.name} as PUBLIC")
    return errors


def check_render_contracts(modules: dict[str, Module], root: Path) -> list[str]:
    errors = []
    for header in modules["RenderContracts"].public_headers() if "RenderContracts" in modules else []:
        for number, line in enumerate(header.read_text(encoding="utf-8").splitlines(), 1):
            if UNSAFE_MEMBER.match(line):
                errors.append(f"{header.relative_to(root).as_posix()}:{number}: "
                              f"render contracts cross threads and hold values only: {line.strip()}")
    return errors


def check(root: Path, manifest: Path, inventory: Path | None) -> list[str]:
    modules, layers = load_rules(manifest, root)
    errors = check_includes(modules, layers, root) + check_render_contracts(modules, root)
    if inventory:
        targets = load_targets(inventory)
        errors += check_links(modules, layers, targets) + check_public_headers(modules, targets, root)
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--inventory", type=Path, help="module inventory written by CMake")
    args = parser.parse_args()
    errors = check(ROOT, ROOT / "cmake/modules.json", args.inventory)
    print("\n".join(errors) or "modules: every dependency follows the rules")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
