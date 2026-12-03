"""Validate project layout, versions, protocol corpus and forbidden files."""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
import re
import subprocess
from pathlib import Path

from _project_tools import ROOT, emit, maya_version, unreal_version

REQUIRED_PATHS = (
    "AGENTS.md",
    "CONTEXT.md",
    "README.md",
    "README_CN.md",
    "CHANGELOG.md",
    "LICENSE",
    "NOTICE",
    ".gitignore",
    ".gitattributes",
    "docs/README.md",
    "docs/workflow.md",
    "maya/MtoULiveLink/install.mel",
    "maya/MtoULiveLink/scripts/MtoULiveLink.py",
    "maya/MtoULiveLink/tests",
    "unreal/MtoULiveLink/MtoULiveLink.uplugin",
    "unreal/MtoULiveLink/Source",
    "protocol/README.md",
    "protocol/conformance.json",
    "protocol/generate_unreal_corpus.py",
    "tools/issue_report.py",
)
FORBIDDEN_DIRS = {
    "__pycache__",
    ".pytest_cache",
    ".mypy_cache",
    ".ruff_cache",
    ".venv",
    "binaries",
    "deriveddatacache",
    "intermediate",
    "saved",
    ".vs",
}
FORBIDDEN_SUFFIXES = (
    ".pyc", ".pyo", ".pyd", ".sln", ".suo", ".opensdf", ".sdf", ".vc.db", ".vc.opendb",
    ".zip", ".7z",
)
TEXT_SUFFIXES = {
    ".py", ".md", ".json", ".ini", ".uplugin", ".uproject", ".cs", ".cpp", ".h", ".inl",
    ".toml", ".yml", ".yaml", ".mel", ".ps1", ".cmd",
}
JSON_SUFFIXES = {".json", ".uplugin"}
ABSOLUTE_PATH_RE = re.compile(
    r"(?<![A-Za-z0-9_])[A-Za-z]:[\\/]|(?<![A-Za-z0-9_.-])/(?:Users|home|private/tmp|var/folders)/"
)
SHIPPED_SOURCE_DIRS = ("maya/MtoULiveLink/scripts", "maya/MtoULiveLink/native",
                       "unreal/MtoULiveLink/Source")
SHIPPED_SOURCE_SUFFIXES = {".py", ".cpp", ".h", ".inl", ".cs"}
LEGAL_HEADER = (
    "Copyright (C) 2026 Alexis-Li",
    "SPDX-License-Identifier: GPL-3.0-only",
    "see NOTICE",
)


def _version_control_paths(root: Path) -> list[Path]:
    """Return tracked and unignored paths, excluding ignored local outputs."""
    command = [
        "git", "-c", "safe.directory={0}".format(root.as_posix()), "-C", str(root),
        "ls-files", "--cached", "--others", "--exclude-standard", "-z",
    ]
    try:
        completed = subprocess.run(command, check=True, capture_output=True)
    except (OSError, subprocess.CalledProcessError):
        return []
    return [
        root / value.decode("utf-8", errors="surrogateescape")
        for value in completed.stdout.split(b"\0")
        if value
    ]


def _iter_files(root: Path):
    for current, directories, files in os.walk(root):
        # A nested checkout (a linked worktree such as .claude/worktrees/<name>)
        # holds another commit's files and is validated from its own root.
        directories[:] = [name for name in directories
                          if name not in {".git", ".tmp", ".worktrees"}
                          and name.lower() not in FORBIDDEN_DIRS
                          and not (Path(current) / name / ".git").exists()]
        for name in files:
            yield Path(current) / name


def _validate_files(root: Path, errors: list[str]) -> None:
    for path in _version_control_paths(root):
        relative_path = path.relative_to(root).as_posix()
        if any(part.lower() in FORBIDDEN_DIRS for part in path.relative_to(root).parts):
            errors.append("version-control-visible generated path: {0}".format(relative_path))
        if path.name.lower().endswith(FORBIDDEN_SUFFIXES):
            errors.append("version-control-visible generated file: {0}".format(relative_path))
    for path in _iter_files(root):
        relative_path = path.relative_to(root).as_posix()
        if path.suffix.lower() not in TEXT_SUFFIXES:
            continue
        try:
            text = path.read_text(encoding="utf-8-sig")
        except UnicodeError:
            errors.append("text file is not UTF-8: {0}".format(relative_path))
            continue
        if ABSOLUTE_PATH_RE.search(text):
            errors.append("machine-specific absolute path in {0}".format(relative_path))
        if path.suffix.lower() in JSON_SUFFIXES:
            try:
                json.loads(text)
            except ValueError as exc:
                errors.append("invalid JSON {0}: {1}".format(relative_path, exc))


def _validate_legal_headers(root: Path, errors: list[str]) -> None:
    sources = [root / "maya/MtoULiveLink/install.mel"]
    for directory in SHIPPED_SOURCE_DIRS:
        sources.extend(
            path for path in (root / directory).rglob("*")
            if path.suffix in SHIPPED_SOURCE_SUFFIXES
        )
    for path in sources:
        if not path.is_file():
            continue
        with path.open(encoding="utf-8-sig") as handle:
            head = "".join(handle.readline() for _ in range(3))
        if not all(line in head for line in LEGAL_HEADER):
            errors.append("missing legal header: {0}".format(
                path.relative_to(root).as_posix()))


def _validate_versions(errors: list[str]) -> None:
    try:
        maya, unreal = maya_version(), unreal_version()
    except (OSError, ValueError) as exc:
        errors.append("invalid product version: {0}".format(exc))
        return
    if maya != unreal:
        errors.append(
            "Maya version {0} differs from Unreal VersionName {1}".format(maya, unreal)
        )


def _validate_conformance(root: Path, errors: list[str]) -> None:
    generator_path = root / "protocol" / "generate_unreal_corpus.py"
    spec = importlib.util.spec_from_file_location("generate_mtou_unreal_corpus", generator_path)
    if spec is None or spec.loader is None:
        errors.append("cannot load MtoU conformance generator")
        return
    module = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(module)
        errors.extend(module.check_generated())
    except (OSError, UnicodeError, ValueError) as exc:
        errors.append("invalid MtoU conformance corpus: {0}".format(exc))


def validate(root: Path = ROOT) -> dict:
    root = root.resolve()
    errors: list[str] = []
    for relative_path in REQUIRED_PATHS:
        if not (root / relative_path).exists():
            errors.append("missing required path: {0}".format(relative_path))
    _validate_files(root, errors)
    _validate_legal_headers(root, errors)
    _validate_versions(errors)
    _validate_conformance(root, errors)
    return {"ok": not errors, "errors": sorted(set(errors))}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="Emit machine-readable output.")
    args = parser.parse_args(argv)
    result = validate()
    emit(result, args.json)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
