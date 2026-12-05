#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Execute every row of the LLVM surface manifest.

Each valid row is compiled on its own. The emitted textual IR must contain the
row's expected construct and, when llvm-as is available, must assemble with the
linked LLVM toolchain. When a row claims to describe LLVM IR, its source must
also assemble with llvm-as, so a row cannot pass by relying on syntax that the
linked LLVM rejects. Rows for pllvm-only syntax opt out with
`skip_source_assemble`. Rows that describe a construct introduced in a newer
LLVM major version set `min_llvm` and are skipped when the linked toolchain is
older; an `expect_llvm<major>` field overrides the expected text for a version.
Rows that only apply to one target set `target` and are compiled for it.
Invalid rows pin the diagnostic for a rejected form. Rows are the source of
truth: adding a construct to the manifest adds a test.
"""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def run(pllvm, llvm_as, row, llvm_major):
    with tempfile.TemporaryDirectory(prefix="pllvm-surface-") as directory:
        directory = Path(directory)
        source = directory / "case.pll"
        llvm_source = directory / "case.ll"
        output = directory / "case.out.ll"
        object_file = directory / "case.bc"
        source.write_text(row["source"])

        if llvm_as and "error" not in row and not row.get("skip_source_assemble"):
            llvm_source.write_text(row["source"])
            assembled_source = subprocess.run(
                [llvm_as, str(llvm_source), "-o", str(object_file)],
                capture_output=True,
                text=True,
            )
            if assembled_source.returncode != 0:
                return (
                    "llvm-as rejected the row source; the row does not "
                    f"describe LLVM {llvm_major} IR:\n" + assembled_source.stderr
                )

        command = [pllvm, "--emit-llvm-text"]
        if row.get("target"):
            command += ["--target", row["target"]]
        command += [str(source), "-o", str(output)]
        result = subprocess.run(command, capture_output=True, text=True)
        if "error" in row:
            if result.returncode == 0:
                return "expected a diagnostic, compilation succeeded"
            if result.returncode < 0:
                return f"compiler crashed with signal {-result.returncode}"
            if row["error"] not in result.stderr:
                return f"diagnostic {row['error']!r} not found in:\n{result.stderr}"
            return None
        if result.returncode != 0:
            return f"compilation failed:\n{result.stderr}"
        text = output.read_text()
        base_expected = row.get(f"expect_llvm{llvm_major}", row["expect"])
        for expected in row.get("expect_all", [base_expected]):
            if expected not in text:
                return f"expected {expected!r} not found in:\n{text}"
        if llvm_as and not row.get("skip_assemble"):
            assembled = subprocess.run(
                [llvm_as, str(output), "-o", str(object_file)],
                capture_output=True,
                text=True,
            )
            if assembled.returncode != 0:
                return f"llvm-as rejected the emitted module:\n{assembled.stderr}"
        return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pllvm", required=True)
    parser.add_argument("--llvm-as")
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
        failure = run(options.pllvm, options.llvm_as, row, options.llvm_major)
        if failure:
            failures.append(f"{row['kind']}:{row['name']}: {failure}")
        elif options.verbose:
            print(f"PASS {row['kind']}:{row['name']}")

    kinds = {}
    for row in rows:
        kinds[row["kind"]] = kinds.get(row["kind"], 0) + 1
    summary = ", ".join(f"{kind}={count}" for kind, count in sorted(kinds.items()))
    if failures:
        print("\n\n".join(failures), file=sys.stderr)
        print(
            f"\n{len(failures)} of {len(rows)} rows failed ({summary})", file=sys.stderr
        )
        return 1
    print(f"All {len(rows)} surface manifest rows passed ({summary})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
