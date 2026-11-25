#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Execute every row of the LLVM 24 surface manifest.

Each valid row is compiled on its own. The emitted textual IR must contain the
row's expected construct and, when llvm-as is available, must assemble with the
pinned LLVM toolchain. Invalid rows pin the diagnostic for a rejected form.
Rows are the source of truth: adding a construct to the manifest adds a test.
"""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def run(pllvm, llvm_as, row):
    with tempfile.TemporaryDirectory(prefix="pllvm-surface-") as directory:
        directory = Path(directory)
        source = directory / "case.pll"
        output = directory / "case.ll"
        object_file = directory / "case.bc"
        source.write_text(row["source"])
        result = subprocess.run(
            [pllvm, "--emit-llvm-text", str(source), "-o", str(output)],
            capture_output=True,
            text=True,
        )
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
        if row["expect"] not in text:
            return f"expected {row['expect']!r} not found in:\n{text}"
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
    parser.add_argument("--verbose", action="store_true")
    options = parser.parse_args()

    rows = json.loads(Path(options.manifest).read_text())
    failures = []
    for row in rows:
        failure = run(options.pllvm, options.llvm_as, row)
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
