#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run the golden instruction parse-tree manifest.

Every valid row names one opcode and the exact dump of its InstructionSyntax
subtree, including token ranges, Type/Operand/Metadata children, and operand
roles. Invalid rows pin the diagnostic produced for a malformed form. Rows
that describe a construct introduced in a newer LLVM major version set
`min_llvm` and are skipped when the linked toolchain is older.
"""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def extract_blocks(dump: str):
    blocks = []
    current = None
    for line in dump.splitlines():
        if line.startswith("InstructionSyntax "):
            if current is not None:
                blocks.append(current)
            current = [line]
        elif current is not None and line.startswith(" "):
            current.append(line)
        else:
            if current is not None:
                blocks.append(current)
                current = None
    if current is not None:
        blocks.append(current)
    return blocks


def block_opcode(block):
    spelling = block[0].split("'")
    return spelling[1] if len(spelling) > 2 else ""


def run(pllvm, source, dump):
    with tempfile.TemporaryDirectory(prefix="pllvm-tree-") as directory:
        path = Path(directory) / "case.pll"
        path.write_text(source)
        command = [pllvm]
        if dump:
            command.append("--dump-parse-tree")
        command.append(str(path))
        result = subprocess.run(command, capture_output=True, text=True)
        return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pllvm", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--llvm-major", type=int, default=24)
    parser.add_argument("--verbose", action="store_true")
    options = parser.parse_args()

    rows = [
        row
        for row in json.loads(Path(options.manifest).read_text())
        if row.get("min_llvm", 23) <= options.llvm_major
    ]
    failures = []
    for row in rows:
        name = row["name"]
        result = run(options.pllvm, row["source"], bool(row.get("tree")))
        if "error" in row:
            if result.returncode == 0:
                failures.append(f"{name}: expected a diagnostic, compilation succeeded")
                continue
            if result.returncode < 0:
                failures.append(
                    f"{name}: compiler crashed with signal {-result.returncode}"
                )
                continue
            if row["error"] not in result.stderr:
                failures.append(
                    f"{name}: diagnostic {row['error']!r} not found in:\n{result.stderr}"
                )
            continue
        if result.returncode != 0:
            failures.append(f"{name}: compilation failed:\n{result.stderr}")
            continue
        blocks = extract_blocks(result.stdout)
        opcode = row["opcode"]
        matches = [block for block in blocks if block_opcode(block) == opcode]
        occurrence = row.get("occurrence", 0)
        if len(matches) <= occurrence:
            failures.append(
                f"{name}: no InstructionSyntax {opcode!r} occurrence {occurrence}"
            )
            continue
        actual = matches[occurrence]
        if actual != row["tree"]:
            diff = "\n".join(
                [
                    f"{name}: golden tree mismatch",
                    "--- expected",
                    *row["tree"],
                    "--- actual",
                    *actual,
                ]
            )
            failures.append(diff)
        elif options.verbose:
            print(f"PASS {name}")

    if failures:
        print("\n\n".join(failures), file=sys.stderr)
        print(f"\n{len(failures)} of {len(rows)} rows failed", file=sys.stderr)
        return 1
    print(f"All {len(rows)} golden instruction tree rows passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
