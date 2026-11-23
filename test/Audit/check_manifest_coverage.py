#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check that the surface manifest covers every implemented LLVM 24 item."""

import argparse
import json
import re
import sys
from pathlib import Path

CONSTANT_ONLY = {"DsoLocalEquivalent", "NoCFI", "PtrAuth"}


def fail(message):
    print(message, file=sys.stderr)
    return 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--semir", required=True)
    parser.add_argument("--attributes", required=True)
    options = parser.parse_args()

    rows = json.loads(Path(options.manifest).read_text())
    seen = set()
    for row in rows:
        key = (row["kind"], row["name"])
        if key in seen:
            return fail(f"duplicate manifest row {key}")
        seen.add(key)
        if "error" not in row and "expect" not in row:
            return fail(f"row {key} has neither expect nor error")

    instructions = {name for kind, name in seen if kind == "instruction"}
    semir = Path(options.semir).read_text()
    opcodes = re.findall(r"PLLVM_OPCODE\((\w+)\)", semir)
    missing_instructions = []
    for opcode in opcodes:
        if opcode == "NAME" or opcode in CONSTANT_ONLY:
            continue
        spelling = "va_arg" if opcode == "VAArg" else opcode.lower()
        if spelling not in instructions:
            missing_instructions.append(opcode)
    if missing_instructions:
        return fail("missing instruction rows: " +
                    ", ".join(sorted(missing_instructions)))

    attributes = {name for kind, name in seen if kind == "attribute"}
    expected_attributes = set(
        Path(options.attributes).read_text().splitlines())
    missing_attributes = expected_attributes - attributes
    if missing_attributes:
        return fail("missing attribute rows: " +
                    ", ".join(sorted(missing_attributes)))

    kinds = {}
    for kind, _ in seen:
        kinds[kind] = kinds.get(kind, 0) + 1
    print("manifest coverage ok: " + ", ".join(
        f"{kind}={count}" for kind, count in sorted(kinds.items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
