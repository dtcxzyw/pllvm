#!/usr/bin/env python3
"""Run clang-tidy on changed lines or on every tracked C and C++ file.

clang-tidy has no persistent result cache, so the pre-commit hook scopes the
work to the lines in the staged diff. `--all` runs the same binary, checks, and
warning policy over the whole tree for CI.
"""

from __future__ import annotations

import glob
import os
import shutil
import subprocess
import sys
from pathlib import Path

from llvm_tool import find_tool

CPP_SUFFIXES = ("*.c", "*.cc", "*.cpp", "*.cxx", "*.h", "*.hh", "*.hpp", "*.hxx")
BUILD_DIRS = ("build/dev", "build/release", "build/asan", "build/ubsan")


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    check = kwargs.pop("check", False)
    return subprocess.run(command, check=check, **kwargs)


def find_tidy_diff() -> str | None:
    configured = os.environ.get("CLANG_TIDY_DIFF")
    if configured:
        return configured
    tidy = find_tool("clang-tidy")
    if tidy is not None:
        bundled = Path(tidy).parent.parent / "share" / "clang" / "clang-tidy-diff.py"
        if bundled.is_file():
            return str(bundled)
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


def find_build_dir(root: Path, required: bool) -> Path | None:
    build_dir = next(
        (
            root / candidate
            for candidate in BUILD_DIRS
            if (root / candidate / "compile_commands.json").is_file()
        ),
        None,
    )
    if build_dir is None:
        message = (
            "clang-tidy: configure a preset to create build/dev/compile_commands.json"
        )
        print(message, file=sys.stderr)
        return None
    if not (build_dir / "bin" / "pllvm").is_file():
        print(
            "clang-tidy: build the preset first so generated headers exist",
            file=sys.stderr,
        )
        return None
    if not required:
        return build_dir
    return build_dir


def run_all(root: Path, build_dir: Path, tidy: str) -> int:
    listed = run(
        ["git", "ls-files", "--", *CPP_SUFFIXES],
        capture_output=True,
        text=True,
        check=True,
    )
    files = [
        name
        for name in listed.stdout.splitlines()
        if not name.startswith("test/Inputs/")
    ]
    if not files:
        print("clang-tidy: no tracked C/C++ files")
        return 0
    return run(
        [tidy, "-p", str(build_dir), "--warnings-as-errors=*", *files]
    ).returncode


def main() -> int:
    arguments = sys.argv[1:]
    unknown = [argument for argument in arguments if argument != "--all"]
    if unknown:
        print(f"clang-tidy: unknown argument '{unknown[0]}'", file=sys.stderr)
        return 2
    all_files = "--all" in arguments

    root = Path(
        run(
            ["git", "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    )

    if all_files:
        build_dir = find_build_dir(root, True)
        if build_dir is None:
            return 1
        tidy = find_tool("clang-tidy")
        if tidy is None:
            print("clang-tidy: clang-tidy was not found", file=sys.stderr)
            return 1
        return run_all(root, build_dir, tidy)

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

    build_dir = find_build_dir(root, False)
    if build_dir is None:
        return 0

    tidy_diff = find_tidy_diff()
    if tidy_diff is None:
        print("clang-tidy: skipped; clang-tidy-diff.py was not found", file=sys.stderr)
        return 0

    tidy = find_tool("clang-tidy")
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
