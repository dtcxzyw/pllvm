#!/usr/bin/env python3
"""Resolve LLVM command-line tools from the configured toolchain.

Builds, clang-format, and clang-tidy must come from the same LLVM installation
so local hooks and CI see the same diagnostics and formatting. Prefer the
toolchain's own bin directory over whatever happens to be first on PATH.
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path


def llvm_bindir() -> Path | None:
    prefix = os.environ.get("PLLVM_LLVM_PREFIX")
    if prefix:
        candidate = Path(prefix) / "bin"
        if candidate.is_dir():
            return candidate
    llvm_config = shutil.which("llvm-config")
    if llvm_config is not None:
        result = subprocess.run(
            [llvm_config, "--bindir"], capture_output=True, text=True
        )
        if result.returncode == 0 and result.stdout.strip():
            candidate = Path(result.stdout.strip())
            if candidate.is_dir():
                return candidate
    return None


def find_tool(name: str) -> str | None:
    """Return the tool from the configured LLVM toolchain, then PATH."""
    bindir = llvm_bindir()
    if bindir is not None:
        candidate = bindir / name
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    return shutil.which(name)
