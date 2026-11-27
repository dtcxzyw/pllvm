#!/usr/bin/env python3
"""Reject redundant moves in return statements.

GCC reports `return std::move(value)` when the value is a local, because the
implicit move already applies. Clang only diagnoses the same-type case, so this
check keeps the conversion case (for example returning `llvm::Error` from a
function returning `llvm::Expected<T>`) out of the tree.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

CPP_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}
PATTERN = re.compile(r"\breturn\s+std::move\(\s*[A-Za-z_][A-Za-z0-9_]*\s*\)")


def violations(text: str) -> list[int]:
    lines: list[int] = []
    for number, line in enumerate(text.splitlines(), 1):
        if line.lstrip().startswith("//"):
            continue
        if PATTERN.search(line):
            lines.append(number)
    return lines


def main(argv: list[str]) -> int:
    failed = False
    for argument in argv:
        path = Path(argument)
        if path.suffix not in CPP_SUFFIXES or not path.is_file():
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for line in violations(text):
            print(
                f"{path}:{line}: redundant std::move in return statement",
                file=sys.stderr,
            )
            failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
