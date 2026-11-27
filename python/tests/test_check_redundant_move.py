"""Tests for the redundant return-move checker."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "check_redundant_move.py"


def run(*paths: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *(str(path) for path in paths)],
        capture_output=True,
        text=True,
    )


def write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def test_rejects_bare_move(tmp_path: Path) -> None:
    source = write(
        tmp_path / "a.cpp", "int f(int value) { return std::move(value); }\n"
    )
    result = run(source)
    assert result.returncode == 1
    assert "redundant std::move" in result.stderr


def test_accepts_dereference_move(tmp_path: Path) -> None:
    source = write(tmp_path / "a.cpp", "int f(Box box) { return std::move(*box); }\n")
    assert run(source).returncode == 0


def test_accepts_direct_return(tmp_path: Path) -> None:
    source = write(tmp_path / "a.cpp", "int f(int value) { return value; }\n")
    assert run(source).returncode == 0


def test_skips_non_cpp_sources(tmp_path: Path) -> None:
    source = write(tmp_path / "a.txt", "return std::move(value);\n")
    assert run(source).returncode == 0
