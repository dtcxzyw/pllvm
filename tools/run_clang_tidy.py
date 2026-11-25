#!/usr/bin/env python3
"""Run clang-tidy on changed lines of staged C and C++ files.

clang-tidy has no persistent result cache, so this hook scopes the work to the
lines in the staged diff. A full clang-tidy run remains in CI.
"""

from __future__ import annotations

import glob
import os
import shutil
import subprocess
import sys
from pathlib import Path

CPP_SUFFIXES = ("*.c", "*.cc", "*.cpp", "*.cxx", "*.h", "*.hh", "*.hpp", "*.hxx")
BUILD_DIRS = ("build/dev", "build/release", "build/asan", "build/ubsan")


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    check = kwargs.pop("check", False)
    return subprocess.run(command, check=check, **kwargs)


def find_tidy_diff() -> str | None:
    configured = os.environ.get("CLANG_TIDY_DIFF")
    if configured:
        return configured
    found = shutil.which("clang-tidy-diff.py")
    if found:
        return found
    patterns = (
        "/usr/lib/llvm-*/share/clang/clang-tidy-diff.py",
        "/usr/local/share/clang/clang-tidy-diff.py",
    )
    matches: list[str] = []
    for pattern in patterns:
        matches.extend(glob.glob(pattern))
    return sorted(matches)[-1] if matches else None


def main() -> int:
    changed = run(
        ["git", "diff", "--cached", "--unified=0", "--no-color", "--", *CPP_SUFFIXES],
        capture_output=True,
        text=True,
    )
    if changed.returncode != 0:
        print(changed.stderr, file=sys.stderr)
        return changed.returncode
    diff = changed.stdout
    if not diff or "+++ b/" not in diff:
        print("clang-tidy: no staged C/C++ changes")
        return 0

    root = Path(
        run(
            ["git", "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    )
    build_dir = next(
        (
            root / candidate
            for candidate in BUILD_DIRS
            if (root / candidate / "compile_commands.json").is_file()
        ),
        None,
    )
    if build_dir is None:
        print(
            "clang-tidy: skipped; configure a preset to create "
            "build/dev/compile_commands.json",
            file=sys.stderr,
        )
        return 0
    if not (build_dir / "bin" / "pllvm").is_file():
        print(
            "clang-tidy: skipped; build the preset first so generated headers exist",
            file=sys.stderr,
        )
        return 0

    tidy_diff = find_tidy_diff()
    if tidy_diff is None:
        print("clang-tidy: skipped; clang-tidy-diff.py was not found", file=sys.stderr)
        return 0

    tidy = shutil.which("clang-tidy")
    if tidy is None:
        print("clang-tidy: skipped; clang-tidy was not found", file=sys.stderr)
        return 0

    command = [
        sys.executable,
        tidy_diff,
        "-p1",
        "-path",
        str(build_dir),
        "-clang-tidy-binary",
        tidy,
        "-j",
        str(os.cpu_count() or 1),
        "-warnings-as-errors",
        "*",
        "-quiet",
    ]
    return run(command, input=diff, text=True).returncode


if __name__ == "__main__":
    raise SystemExit(main())
