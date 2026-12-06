#!/usr/bin/env python3
"""Run a libFuzzer target and suppress known upstream failures.

The scheduled fuzz job must not fail on bugs in the LLVM and clang code that
the targets exercise. A suppression lists the target, the output substrings
that identify the failure, and the reason. A suppressed run still prints the
complete fuzzer output, but its exit status is treated as success.
"""

from __future__ import annotations

import subprocess
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SUPPRESSIONS = ROOT / "fuzz" / "suppressions.toml"


@dataclass(frozen=True)
class Suppression:
    target: str
    patterns: tuple[str, ...]
    reason: str


def load_suppressions(path: Path = DEFAULT_SUPPRESSIONS) -> list[Suppression]:
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    suppressions: list[Suppression] = []
    for raw in data.get("suppress", []):
        target = raw.get("target")
        patterns = raw.get("patterns")
        reason = raw.get("reason")
        if not isinstance(target, str) or not target:
            raise ValueError("suppression target must be a non-empty string")
        if (
            not isinstance(patterns, list)
            or not patterns
            or not all(isinstance(pattern, str) and pattern for pattern in patterns)
        ):
            raise ValueError(f"suppression for '{target}' needs output patterns")
        if not isinstance(reason, str) or not reason:
            raise ValueError(f"suppression for '{target}' needs a reason")
        suppressions.append(Suppression(target, tuple(patterns), reason))
    return suppressions


def find_suppression(
    target: str, output: str, suppressions: list[Suppression]
) -> Suppression | None:
    for suppression in suppressions:
        if suppression.target == target and all(
            pattern in output for pattern in suppression.patterns
        ):
            return suppression
    return None


def run(command: list[str], target: str, suppressions: list[Suppression]) -> int:
    completed = subprocess.run(
        command, capture_output=True, text=True, errors="replace"
    )
    sys.stdout.write(completed.stdout)
    sys.stderr.write(completed.stderr)
    if completed.returncode == 0:
        return 0
    suppression = find_suppression(
        target, completed.stdout + completed.stderr, suppressions
    )
    if suppression is not None:
        print(
            f"fuzz: suppressed known failure for {target}: {suppression.reason}",
            file=sys.stderr,
        )
        return 0
    if completed.returncode < 0:
        return 128 - completed.returncode
    return completed.returncode


def main(argv: list[str]) -> int:
    if not argv:
        print("usage: run_fuzz.py <fuzzer> [libFuzzer options...]", file=sys.stderr)
        return 2
    try:
        suppressions = load_suppressions()
    except (OSError, ValueError) as error:
        print(f"fuzz: cannot load suppressions: {error}", file=sys.stderr)
        return 2
    return run(argv, Path(argv[0]).name, suppressions)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
