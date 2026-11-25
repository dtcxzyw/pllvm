#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check that every instruction in a textual LLVM module carries !dbg."""

import re
import sys
from pathlib import Path


def main() -> int:
    text = Path(sys.argv[1]).read_text().splitlines()
    in_function = False
    missing = []
    for number, line in enumerate(text, 1):
        stripped = line.strip()
        if stripped.startswith("define "):
            in_function = True
            continue
        if in_function and stripped == "}":
            in_function = False
            continue
        if not in_function or not stripped or stripped.startswith(";"):
            continue
        if stripped.startswith("#dbg_"):
            continue
        code = stripped.split(";", 1)[0].strip()
        if code.endswith(":"):
            continue
        if re.match(r"^[A-Za-z][A-Za-z0-9_.-]*\s*\(", stripped):
            continue
        if "!dbg " not in stripped:
            missing.append(number)
    if missing:
        print(f"instructions without !dbg on lines {missing}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
