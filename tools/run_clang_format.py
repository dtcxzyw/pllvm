#!/usr/bin/env python3
"""Run the clang-format that belongs to the configured LLVM toolchain."""

from __future__ import annotations

import subprocess
import sys

from llvm_tool import find_tool


def main(argv: list[str]) -> int:
    clang_format = find_tool("clang-format")
    if clang_format is None:
        print("clang-format: skipped; clang-format was not found", file=sys.stderr)
        return 0
    return subprocess.run([clang_format, *argv]).returncode


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
