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


def test_accepts_c_header(tmp_path: Path) -> None:
    source = write(tmp_path / "a.h", f"// {HEADER}\n#pragma once\n")
    assert run(source).returncode == 0


def test_rejects_missing_header(tmp_path: Path) -> None:
    source = write(tmp_path / "a.cpp", "int main() { return 0; }\n")
    result = run(source)
    assert result.returncode == 1
    assert "expected '// SPDX-License-Identifier: Apache-2.0'" in result.stderr


def test_rejects_wrong_license(tmp_path: Path) -> None:
    source = write(tmp_path / "a.cpp", "// SPDX-License-Identifier: MIT\n")
    result = run(source)
    assert result.returncode == 1
    assert "Apache-2.0" in result.stderr


def test_skips_non_cpp_sources(tmp_path: Path) -> None:
    cmake = write(tmp_path / "CMakeLists.txt", "# no SPDX header\n")
    python = write(tmp_path / "a.py", "print('hello')\n")
    shell = write(tmp_path / "a.sh", "#!/bin/sh\n")
    markdown = write(tmp_path / "README.md", "# Documentation\n")
    assert run(cmake, python, shell, markdown).returncode == 0
