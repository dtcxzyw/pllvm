#!/usr/bin/env python3
"""Check the SPDX license header at the top of C and C++ source files."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

SPDX = "SPDX-License-Identifier: Apache-2.0"

SKIP_DIRS = {".git", ".venv", "build", "node_modules", "third_party", "work"}

CPP_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}


def is_cpp_source(path: Path) -> bool:
    return path.suffix in CPP_SUFFIXES


def skipped(path: Path) -> bool:
    return any(part in SKIP_DIRS for part in path.parts)


def check_file(path: Path) -> str | None:
    if not is_cpp_source(path) or skipped(path) or not path.is_file():
        return None

    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except UnicodeDecodeError:
        return f"{path}: not valid UTF-8"

    expected = f"// {SPDX}"
    actual = lines[0].rstrip() if lines else ""
    if actual == expected:
        return None
    return f"{path}:1: expected {expected!r}"


def check_paths(paths: list[Path]) -> list[str]:
    errors = []
    for path in paths:
        error = check_file(path)
        if error is not None:
            errors.append(error)
    return errors


def git_tracked_files() -> list[Path]:
    result = subprocess.run(
        ["git", "ls-files", "-z"],
        check=True,
        capture_output=True,
        text=False,
    )
    return [Path(name) for name in result.stdout.decode().split("\0") if name]


def main(argv: list[str]) -> int:
    paths = [Path(arg) for arg in argv[1:]]
    if not paths:
        try:
            paths = git_tracked_files()
        except (OSError, subprocess.CalledProcessError) as error:
            print(f"check-spdx: cannot list tracked files: {error}", file=sys.stderr)
            return 2

    errors = check_paths(paths)
    for error in errors:
        print(error, file=sys.stderr)
    if errors:
        print(
            f"check-spdx: {len(errors)} C/C++ file(s) missing the Apache-2.0 "
            "SPDX header",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
