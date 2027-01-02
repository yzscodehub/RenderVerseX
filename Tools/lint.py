"""Checks for changed code only: format, file size, commit subjects, clang-tidy. Run by rvx.py lint."""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STYLE = ROOT / ".clang-format"
MAX_LINES = 1500
# A fix may need a few more lines. New features belong in new files.
MAX_GROWTH = 20
SUFFIXES = (".cpp", ".h")
TIDY_TREE = ROOT / "build/tidy"
SUBJECT = re.compile(r"(feat|fix|refactor|perf|style|test|docs|build|ci|chore)(\([a-z0-9,/-]+\))?: \S.*")


def git(*arguments: str) -> str:
    return subprocess.run(["git", *arguments], cwd=ROOT, capture_output=True, text=True,
                          encoding="utf-8", check=True).stdout


def find_in_visual_studio(pattern: str) -> str:
    installer = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if installer.is_file():
        found = subprocess.run([str(installer), "-latest", "-products", "*", "-find", pattern],
                               capture_output=True, text=True).stdout
        if found.strip():
            return found.splitlines()[0]
    raise SystemExit(f"{pattern} was not found. Install the C++ and C++ Clang tools of Visual Studio.")


def find_tool(name: str) -> str:
    return shutil.which(name) or find_in_visual_studio(rf"VC\Tools\Llvm\x64\bin\{name}.exe")


def parse_changed_lines(diff: str) -> dict[str, list[tuple[int, int]]]:
    """Line ranges that a diff without context adds or changes, by file."""
    ranges: dict[str, list[tuple[int, int]]] = {}
    current = None
    for line in diff.splitlines():
        if line.startswith("+++ "):
            current = line[6:] if line.startswith("+++ b/") else None
        elif current and (match := re.match(r"@@ -\S+ \+(\d+)(?:,(\d+))? @@", line)):
            first, count = int(match[1]), int(match[2] or 1)
            if count:
                ranges.setdefault(current, []).append((first, first + count - 1))
    return ranges


def namespace_style(text: str) -> str:
    """Files either indent the content of their outer namespace or they do not. Keep what a file does."""
    match = re.search(r"^namespace [\w:]+\s*\{[^\n]*\n(?P<body>.*)", text, re.MULTILINE | re.DOTALL)
    for line in match["body"].splitlines() if match else []:
        if line.strip() and not line.lstrip().startswith("#"):
            return "All" if line.startswith("    ") else "Inner"
    return "Inner"


def check_format(tool: str, path: str, ranges: list[tuple[int, int]], fix: bool) -> str:
    file = ROOT / path
    original = file.read_bytes()
    style = re.sub(r"(?m)^NamespaceIndentation: .*$", f"NamespaceIndentation: {namespace_style(original.decode('utf-8'))}",
                   STYLE.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory() as folder:
        style_file = Path(folder) / "style"
        style_file.write_text(style, encoding="utf-8")
        result = subprocess.run([tool, f"--style=file:{style_file}", *(f"--lines={a}:{b}" for a, b in ranges),
                                 f"--assume-filename={file}"], input=original, capture_output=True)
    if result.returncode:
        return f"{path}: clang-format failed: {result.stderr.decode(errors='replace').strip()}"
    if result.stdout == original:
        return ""
    if fix:
        file.write_bytes(result.stdout)
        return f"{path}: formatted"
    before, after = original.splitlines(), result.stdout.splitlines()
    first = next((i for i, (a, b) in enumerate(zip(before, after), 1) if a != b), min(len(before), len(after)))
    return f"{path}:{first}: not formatted"


def check_size(path: str, lines: int, lines_before: int | None) -> str:
    """Large files may not appear, and the ones that exist may hardly grow."""
    if lines <= MAX_LINES or not path.startswith(("Source/", "Samples/", "Tools/")):
        return ""
    if lines_before is None or lines_before <= MAX_LINES:
        return f"{path}: {lines} lines, the limit is {MAX_LINES}"
    return f"{path}: grew from {lines_before} to {lines} lines" if lines > lines_before + MAX_GROWTH else ""


def lines_at(base: str, path: str) -> int | None:
    result = subprocess.run(["git", "show", f"{base}:{path}"], cwd=ROOT, capture_output=True)
    return result.stdout.count(b"\n") if result.returncode == 0 else None


def configure_tidy() -> None:
    """clang-tidy needs the compile commands. Ninja writes them without building anything."""
    installed = ROOT / "build/win_x64_release/vcpkg_installed"
    toolchain = Path(os.environ.get("VCPKG_ROOT", "")) / "scripts/buildsystems/vcpkg.cmake"
    if not toolchain.is_file() or not installed.is_dir():
        raise SystemExit("Set VCPKG_ROOT and build the Release tree first.")
    script = ROOT / "build/configure_tidy.bat"
    script.write_text(f"""@echo off
call "{find_in_visual_studio("VC/Auxiliary/Build/vcvars64.bat")}" >nul || exit /b 1
cmake -S "{ROOT}" -B "{TIDY_TREE}" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON ^
  "-DCMAKE_TOOLCHAIN_FILE={toolchain.as_posix()}" -DVCPKG_MANIFEST_INSTALL=OFF ^
  "-DVCPKG_INSTALLED_DIR={installed.as_posix()}" -DVCPKG_TARGET_TRIPLET=x64-windows
""", encoding="utf-8")
    result = subprocess.run(["cmd", "/c", str(script)], capture_output=True, text=True, errors="replace")
    if result.returncode:
        raise SystemExit("The tree for clang-tidy could not be configured:\n" + result.stdout[-2000:] + result.stderr[-2000:])


def check_tidy(changed: dict[str, list[tuple[int, int]]]) -> list[str]:
    """Tests are left out: they are large and a mistake there does not reach the engine."""
    files = sorted(path for path in changed if path.endswith(".cpp") and path.startswith(("Source/", "Samples/")))
    if not files:
        return []
    configure_tidy()
    commands = json.loads((TIDY_TREE / "compile_commands.json").read_text(encoding="utf-8"))
    known = {os.path.normcase(os.path.normpath(entry["file"])) for entry in commands}
    tool = find_tool("clang-tidy")

    def run_one(path: str) -> list[str]:
        if os.path.normcase(os.path.normpath(ROOT / path)) not in known:
            return []  # not part of this platform
        lines = json.dumps([{"name": Path(path).name, "lines": [list(span) for span in changed[path]]}])
        result = subprocess.run([tool, "-p", str(TIDY_TREE), "--quiet", f"--line-filter={lines}",
                                 "--extra-arg=-Wno-everything", path], cwd=ROOT, capture_output=True, text=True,
                                encoding="utf-8", errors="replace")
        found = [line.replace(str(ROOT) + os.sep, "") for line in result.stdout.splitlines()
                 if " warning: " in line or " error: " in line]
        if result.returncode and not found:
            found = [f"{path}: clang-tidy failed: {result.stderr.strip()[-300:]}"]
        return found

    with ThreadPoolExecutor(6) as pool:
        return [line for result in pool.map(run_one, files) for line in result]


def check_subjects(subjects: list[str]) -> list[str]:
    return [f"commit subject is not 'type(scope): subject': {subject}" for subject in subjects
            if not SUBJECT.fullmatch(subject) and not subject.startswith("Merge ")]


def run(base: str | None = None, fix: bool = False, tidy: bool = False) -> int:
    base = base or git("merge-base", "HEAD", "origin/master").strip()
    patterns = [f"*{suffix}" for suffix in SUFFIXES]
    changed = parse_changed_lines(git("diff", "-U0", "--no-color", "--no-ext-diff", "--ignore-cr-at-eol",
                                      base, "--", *patterns))
    for path in git("ls-files", "--others", "--exclude-standard", "--", *patterns).splitlines():
        changed[path] = [(1, (ROOT / path).read_bytes().count(b"\n") + 1)]
    tool = find_tool("clang-format") if changed else ""
    with ThreadPoolExecutor() as pool:
        findings = [line for line in pool.map(lambda item: check_format(tool, *item, fix), sorted(changed.items()))
                    if line]
    notes = [line for line in findings if line.endswith(": formatted")]
    problems = [line for line in findings if line not in notes]
    for path in sorted(changed):
        problems.append(check_size(path, (ROOT / path).read_bytes().count(b"\n"), lines_at(base, path)))
    unpushed = subprocess.run(["git", "log", "--format=%s", "@{upstream}..HEAD"], cwd=ROOT, capture_output=True,
                              text=True, encoding="utf-8")
    problems += check_subjects(unpushed.stdout.splitlines())
    if tidy:
        problems += check_tidy(changed)
    problems = [line for line in problems if line]
    for line in [*notes, *problems]:
        print(f"  {line}")
    print(f"lint: {len(changed)} changed files, {len(problems)} problems")
    return 1 if problems else 0
