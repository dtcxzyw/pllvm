from __future__ import annotations

import io
import json
import sys
from pathlib import Path

import pytest

from pllvm_pkg.fix import (
    DiagnosticParseError,
    FixApplyError,
    FixFileError,
    FixIt,
    apply_fixes,
    fix,
    parse_diagnostics,
    run_check,
)

_FAKE_COMPILER = """\
import json
import sys
from pathlib import Path

root = Path.cwd()


def emit(record):
    print(json.dumps(record), file=sys.stderr, flush=True)


def emit_fix(path, text, needle, replacement):
    start = text.index(needle)
    prefix = text[:start]
    line = prefix.count("\\n") + 1
    column = len(prefix.rsplit("\\n", 1)[-1]) + 1
    offset = len(prefix.encode())
    end = offset + len(needle.encode())
    emit(
        {
            "id": "warn_test",
            "severity": "warning",
            "message": "replace " + needle,
            "file": str(path),
            "line": line,
            "column": column,
            "offset": offset,
            "end_offset": offset,
            "notes": [],
            "fix_its": [
                {
                    "file": str(path),
                    "line": line,
                    "column": column,
                    "start": offset,
                    "end": end,
                    "replacement": replacement,
                }
            ],
        }
    )

"""


def _install_fake_compiler(tmp_path: Path, body: str) -> list[str]:
    script = tmp_path / "fake_compiler.py"
    script.write_text(_FAKE_COMPILER + body, encoding="utf-8")
    return [sys.executable, str(script)]


def _record(
    path: Path,
    text: str,
    needle: str,
    replacement: str,
    *,
    identifier: str = "warn_test",
    severity: str = "warning",
) -> dict:
    start = text.index(needle)
    prefix = text[:start]
    line = prefix.count("\n") + 1
    column = len(prefix.rsplit("\n", 1)[-1]) + 1
    offset = len(prefix.encode())
    end = offset + len(needle.encode())
    return {
        "id": identifier,
        "severity": severity,
        "message": "replace " + needle,
        "file": str(path),
        "line": line,
        "column": column,
        "offset": offset,
        "end_offset": offset,
        "notes": [],
        "fix_its": [
            {
                "file": str(path),
                "line": line,
                "column": column,
                "start": offset,
                "end": end,
                "replacement": replacement,
            }
        ],
    }


def test_parse_diagnostics_reads_records_and_ignores_package_events(tmp_path):
    path = tmp_path / "main.pll"
    text = "one two\n"
    record = _record(path, text, "two", "three")
    stream = io.StringIO(
        json.dumps({"reason": "build-finished", "success": True})
        + "\n"
        + json.dumps(record)
        + "\n\n"
    )

    diagnostics = parse_diagnostics(stream)

    assert len(diagnostics) == 1
    diagnostic = diagnostics[0]
    assert diagnostic.id == "warn_test"
    assert diagnostic.severity == "warning"
    assert diagnostic.message == "replace two"
    assert diagnostic.file == str(path)
    assert (diagnostic.line, diagnostic.column) == (1, 5)
    assert (diagnostic.offset, diagnostic.end_offset) == (4, 4)
    assert diagnostic.notes == []
    assert len(diagnostic.fix_its) == 1
    fix_it = diagnostic.fix_its[0]
    assert (fix_it.start, fix_it.end) == (4, 7)
    assert fix_it.replacement == "three"


def test_parse_diagnostics_accepts_missing_location_fields():
    stream = io.StringIO(
        json.dumps(
            {
                "id": "err_test",
                "severity": "error",
                "message": "no location",
                "notes": [{"message": "detached note"}],
                "fix_its": [],
            }
        )
        + "\n"
    )

    [diagnostic] = parse_diagnostics(stream)

    assert diagnostic.file is None
    assert diagnostic.line is None
    assert diagnostic.offset is None
    assert diagnostic.notes[0].message == "detached note"
    assert diagnostic.notes[0].file is None


def test_apply_fixes_changes_multiple_ranges_in_one_file(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("alpha beta gamma\n", encoding="utf-8")
    text = path.read_text(encoding="utf-8")
    records = [
        _record(path, text, "alpha", "ALPHA"),
        _record(path, text, "gamma", "GAMMA"),
    ]
    fixes = [
        fix_it
        for record in records
        for fix_it in parse_diagnostics(io.StringIO(json.dumps(record)))[0].fix_its
    ]

    changed = apply_fixes(fixes)

    assert changed == [str(path)]
    assert path.read_text(encoding="utf-8") == "ALPHA beta GAMMA\n"


def test_apply_fixes_changes_multiple_files(tmp_path):
    first = tmp_path / "first.pll"
    second = tmp_path / "second.pll"
    first.write_text("first value\n", encoding="utf-8")
    second.write_text("second value\n", encoding="utf-8")

    changed = apply_fixes(
        [
            FixIt(file=str(first), start=0, end=5, replacement="FIRST"),
            FixIt(file=str(second), start=0, end=6, replacement="SECOND"),
        ]
    )

    assert changed == [str(first), str(second)]
    assert first.read_text(encoding="utf-8") == "FIRST value\n"
    assert second.read_text(encoding="utf-8") == "SECOND value\n"


def test_byte_offsets_are_not_character_offsets(tmp_path):
    path = tmp_path / "utf8.pll"
    path.write_text("é foo\n", encoding="utf-8")

    changed = apply_fixes([FixIt(str(path), 3, 6, "bar")])

    assert changed == [str(path)]
    assert path.read_text(encoding="utf-8") == "é bar\n"


def test_overlapping_fixes_are_rejected(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("abcdef\n", encoding="utf-8")

    with pytest.raises(FixApplyError, match="overlap"):
        apply_fixes([FixIt(str(path), 0, 3, "x"), FixIt(str(path), 1, 4, "y")])

    assert path.read_text(encoding="utf-8") == "abcdef\n"


def test_out_of_range_fix_is_rejected(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("abc\n", encoding="utf-8")

    with pytest.raises(FixApplyError, match="out of range"):
        apply_fixes([FixIt(str(path), 0, 5, "x")])

    assert path.read_text(encoding="utf-8") == "abc\n"


def test_missing_file_reports_a_clear_error(tmp_path):
    path = tmp_path / "missing.pll"

    with pytest.raises(FixFileError, match="cannot read"):
        apply_fixes([FixIt(str(path), 0, 0, "x")])


def test_fix_converges_over_multiple_iterations(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("one\n", encoding="utf-8")
    command = _install_fake_compiler(
        tmp_path,
        """\
path = root / "main.pll"
text = path.read_text(encoding="utf-8")
if "one" in text:
    emit_fix(path, text, "one", "two")
elif "two" in text:
    emit_fix(path, text, "two", "three")
""",
    )

    summary = fix(command, tmp_path)

    assert path.read_text(encoding="utf-8") == "three\n"
    assert summary.changed_files == [str(path)]
    assert summary.applied_fixes == 2
    assert summary.iterations == 2
    assert summary.remaining_diagnostics == []


def test_fix_is_idempotent(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("before\n", encoding="utf-8")
    command = _install_fake_compiler(
        tmp_path,
        """\
path = root / "main.pll"
text = path.read_text(encoding="utf-8")
if "before" in text:
    emit_fix(path, text, "before", "after")
""",
    )

    first = fix(command, tmp_path)
    second = fix(command, tmp_path)

    assert path.read_text(encoding="utf-8") == "after\n"
    assert first.changed_files == [str(path)]
    assert first.applied_fixes == 1
    assert first.iterations == 1
    assert second.changed_files == []
    assert second.applied_fixes == 0
    assert second.iterations == 0
    assert second.remaining_diagnostics == []


def test_run_check_returns_diagnostics_from_the_compiler(tmp_path):
    path = tmp_path / "main.pll"
    path.write_text("before\n", encoding="utf-8")
    command = _install_fake_compiler(
        tmp_path,
        """\
path = root / "main.pll"
text = path.read_text(encoding="utf-8")
emit_fix(path, text, "before", "after")
""",
    )

    diagnostics = run_check(command, tmp_path)

    assert len(diagnostics) == 1
    assert diagnostics[0].fix_its[0].replacement == "after"


def test_malformed_json_reports_the_line_number():
    with pytest.raises(DiagnosticParseError, match="line 2"):
        parse_diagnostics(io.StringIO("\n{not json}\n"))
