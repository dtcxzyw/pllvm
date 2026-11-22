# SPDX-License-Identifier: Apache-2.0
"""Tests for the SPDX header checker."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "check_spdx.py"
HEADER = "SPDX-License-Identifier: Apache-2.0"


def run(*paths: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *(str(path) for path in paths)],
        capture_output=True,
        text=True,
    )


def write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def test_accepts_cpp_header(tmp_path: Path) -> None:
    source = write(tmp_path / "a.cpp", f"// {HEADER}\nint main() {{ return 0; }}\n")
    assert run(source).returncode == 0


def test_accepts_hash_header(tmp_path: Path) -> None:
    source = write(tmp_path / "CMakeLists.txt", f"# {HEADER}\nproject(x)\n")
    assert run(source).returncode == 0


def test_accepts_shebang_after_first_line(tmp_path: Path) -> None:
    source = write(tmp_path / "script.sh", f"#!/bin/sh\n# {HEADER}\nexit 0\n")
    assert run(source).returncode == 0


def test_rejects_missing_header(tmp_path: Path) -> None:
    source = write(tmp_path / "a.py", "print('hello')\n")
    result = run(source)
    assert result.returncode == 1
    assert "expected '# SPDX-License-Identifier: Apache-2.0'" in result.stderr


def test_rejects_wrong_license(tmp_path: Path) -> None:
    source = write(tmp_path / "a.c", "// SPDX-License-Identifier: MIT\n")
    result = run(source)
    assert result.returncode == 1
    assert "Apache-2.0" in result.stderr


def test_skips_non_source(tmp_path: Path) -> None:
    source = write(tmp_path / "README.md", "# Documentation\n")
    assert run(source).returncode == 0
