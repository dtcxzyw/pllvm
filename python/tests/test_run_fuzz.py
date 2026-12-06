"""Tests for the libFuzzer suppression runner."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest
from tools import run_fuzz

SCRIPT = (
    "import sys\n"
    "print('SUMMARY: libFuzzer: timeout')\n"
    "print('clang::Parser::TryAnnotateTypeOrScopeTokenAfterScopeSpec')\n"
    "sys.exit(70)\n"
)


def command(script: str) -> list[str]:
    return [sys.executable, "-c", script]


def test_load_suppressions(tmp_path: Path) -> None:
    path = tmp_path / "suppressions.toml"
    path.write_text(
        """
[[suppress]]
target = "FuzzCImport"
patterns = ["SUMMARY: libFuzzer: timeout", "clang::Parser::"]
reason = "upstream hang"
""",
        encoding="utf-8",
    )

    assert run_fuzz.load_suppressions(path) == [
        run_fuzz.Suppression(
            "FuzzCImport",
            ("SUMMARY: libFuzzer: timeout", "clang::Parser::"),
            "upstream hang",
        )
    ]


def test_load_rejects_an_empty_pattern_list(tmp_path: Path) -> None:
    path = tmp_path / "suppressions.toml"
    path.write_text(
        """
[[suppress]]
target = "FuzzCImport"
patterns = []
reason = "upstream hang"
""",
        encoding="utf-8",
    )

    with pytest.raises(ValueError, match="needs output patterns"):
        run_fuzz.load_suppressions(path)


def test_suppression_requires_every_pattern_and_the_right_target() -> None:
    suppression = run_fuzz.Suppression(
        "FuzzCImport",
        ("timeout", "clang::Parser::"),
        "upstream hang",
    )
    suppressions = [suppression]

    assert (
        run_fuzz.find_suppression(
            "FuzzCImport", "timeout in clang::Parser::", suppressions
        )
        == suppression
    )
    assert run_fuzz.find_suppression("FuzzCImport", "timeout", suppressions) is None
    assert (
        run_fuzz.find_suppression(
            "FuzzCodeGen", "timeout in clang::Parser::", suppressions
        )
        is None
    )


def test_matching_failure_is_suppressed(capsys: pytest.CaptureFixture[str]) -> None:
    suppressions = [
        run_fuzz.Suppression(
            "FuzzCImport",
            ("SUMMARY: libFuzzer: timeout", "clang::Parser::"),
            "upstream hang",
        )
    ]

    assert run_fuzz.run(command(SCRIPT), "FuzzCImport", suppressions) == 0
    assert "suppressed known failure for FuzzCImport" in capsys.readouterr().err


def test_unknown_failure_propagates(capsys: pytest.CaptureFixture[str]) -> None:
    suppressions = [
        run_fuzz.Suppression("FuzzCImport", ("different failure",), "upstream hang")
    ]

    assert run_fuzz.run(command(SCRIPT), "FuzzCImport", suppressions) == 70
    assert "suppressed known failure" not in capsys.readouterr().err
