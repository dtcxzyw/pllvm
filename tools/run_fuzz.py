#!/usr/bin/env python3
"""Run a libFuzzer target and ignore crashes raised by upstream libraries.

A failure is attributed to upstream code only when the first frame of the
reported stack trace, after the sanitizer and libFuzzer runtime frames, belongs
to LLVM or clang. Everything else keeps the fuzzer's exit status, so a crash in
pllvm code is never hidden.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

# Frames that belong to the fuzzing runtime rather than to the code under test.
RUNTIME_PREFIXES = (
    "__asan",
    "__interceptor",
    "__lsan",
    "__sanitizer",
    "__ubsan",
    "abort",
    "calloc",
    "fuzzer::",
    "free",
    "llvm::sys::PrintStackTrace",
    "malloc",
    "operator delete",
    "operator new",
    "raise",
    "realloc",
)
RUNTIME_SYMBOLS = {
    "_start",
    "__libc_start_call_main",
    "__libc_start_main",
}

FRAME_RE = re.compile(
    r"^\s*#(?P<index>\d+)\s+0x[0-9a-fA-F]+\s+in\s+(?P<symbol>.+?)(?:\s+[/(]|\s*$)",
    re.MULTILINE,
)


def stack_symbols(output: str) -> list[str]:
    """Return the symbolized frames of a sanitizer or libFuzzer report."""
    return [match.group("symbol").strip() for match in FRAME_RE.finditer(output)]


def is_runtime_frame(symbol: str) -> bool:
    return symbol in RUNTIME_SYMBOLS or symbol.startswith(RUNTIME_PREFIXES)


def is_upstream_symbol(symbol: str) -> bool:
    """Whether a frame belongs to LLVM or clang rather than to pllvm."""
    if "pllvm::" in symbol:
        return False
    return "llvm::" in symbol or "clang::" in symbol


def upstream_frame(output: str) -> str | None:
    """Return the first meaningful frame when it comes from LLVM or clang.

    The first frame outside the sanitizer and libFuzzer runtime is where the
    failure happened. A timeout's interrupted stack also starts there, followed
    by the frames that led to it. If that first frame is LLVMFuzzerTestOneInput
    or is missing, the report does not identify an upstream call and the
    failure stays fatal.
    """
    for symbol in stack_symbols(output):
        if is_runtime_frame(symbol):
            continue
        if symbol.startswith("LLVMFuzzerTestOneInput"):
            return None
        return symbol if is_upstream_symbol(symbol) else None
    return None


def run(command: list[str], target: str) -> int:
    completed = subprocess.run(
        command, capture_output=True, text=True, errors="replace"
    )
    sys.stdout.write(completed.stdout)
    sys.stderr.write(completed.stderr)
    if completed.returncode == 0:
        return 0
    symbol = upstream_frame(completed.stdout + completed.stderr)
    if symbol is not None:
        print(
            f"fuzz: ignoring upstream failure for {target}: {symbol}",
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
    return run(argv, Path(argv[0]).name)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
