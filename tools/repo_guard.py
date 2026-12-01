#!/usr/bin/env python3
"""Guard scanner that prevents game dumps, keys, generated code, or BOTW leftovers from entering Git or packages."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path, PurePosixPath
from typing import Iterable, List

FORBIDDEN_PATH_PREFIXES = ("work/", "generated/", "extracted/", "base/exefs/", "base/romfs/")
FORBIDDEN_EXTENSIONS = (".nso", ".npdm", ".nca", ".nsp", ".xci", ".nup", ".keys", ".bfres", ".bntx", ".bars")
FORBIDDEN_FILENAMES = ("prod.keys", "title.keys", "main.npdm", "rtld", "subsdk0")
BOTW_MARKERS = (
    "de0b6ac4efc1dda7",
    "cd57b23fa4bbad65",
    "SAVAGEWIND_",
    "swgame_tables",
    "swgame.dylib",
    "swgame.so",
    "swgame.dll",
)


def check_paths(paths: Iterable[str]) -> List[str]:
    violations: List[str] = []
    for raw in paths:
        norm = PurePosixPath(raw.replace("\\", "/")).as_posix()
        if norm.startswith("./"):
            norm = norm[2:]
        if norm.startswith("third_party/"):
            continue
        for prefix in FORBIDDEN_PATH_PREFIXES:
            if norm.startswith(prefix) or f"/{prefix}" in norm:
                violations.append(f"ruta prohibida ({prefix}): {norm}")
        lower = norm.lower()
        for ext in FORBIDDEN_EXTENSIONS:
            if lower.endswith(ext):
                violations.append(f"extensión prohibida ({ext}): {norm}")
        name = PurePosixPath(norm).name
        if name in FORBIDDEN_FILENAMES:
            violations.append(f"fichero del juego/claves prohibido ({name}): {norm}")
    return violations


def check_clean_sources(root: Path) -> List[str]:
    violations: List[str] = []
    for sub in ("tools", "port", "ps5", "legacy"):  # 2026-11-16: mkw-recomp vive en port/, lo propio congelado en legacy/
        base = root / sub
        if not base.exists():
            continue
        for item in base.rglob("*"):
            if not item.is_file() or item.name == "repo_guard.py":
                continue
            if item.suffix not in (".py", ".c", ".h", ".cpp", ".hpp", ".sh"):
                continue
            text = item.read_text(encoding="utf-8", errors="replace")
            rel = item.relative_to(root).as_posix()
            for marker in BOTW_MARKERS:
                if marker in text:
                    violations.append(f"resto de BOTW/SavageWind ({marker}) en {rel}")
    return violations


def git_tracked_and_untracked(root: Path) -> List[str]:
    out = subprocess.check_output(
        ["git", "-C", str(root), "ls-files", "--cached", "--others", "--exclude-standard"],
        text=True,
    )
    return [line.strip() for line in out.splitlines() if line.strip()]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", nargs="?", type=Path, default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args()
    root = args.root.resolve()

    paths = git_tracked_and_untracked(root)
    violations = check_paths(paths) + check_clean_sources(root)
    if violations:
        for v in violations:
            print(f"repo_guard error: {v}", file=sys.stderr)
        return 2
    print(f"repo_guard: OK ({len(paths)} rutas verificadas, 0 fugas de dump/generated/BOTW)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
