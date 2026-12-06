"""Apply compiler fix-its from machine-readable diagnostics.

The compiler writes one JSON object per line with ``--error-format=json``.
The stable schema is::

    {
      "id": "warn_import_unused",
      "severity": "warning",
      "message": "unused import 'util'",
      "file": "src/main.pll",
      "line": 1,
      "column": 1,
      "offset": 0,
      "end_offset": 0,
      "notes": [
        {"file": "src/main.pll", "line": 1, "column": 1, "message": "..."}
      ],
      "fix_its": [
        {
          "file": "src/main.pll",
          "line": 1,
          "column": 1,
          "start": 0,
          "end": 11,
          "replacement": ""
        }
      ]
    }

Location fields are omitted as a group when the primary location is invalid.
A note omits its location fields when it has no location. Fix-its always carry a
complete range here because the compiler drops invalid fix-its. Lines and
columns are one-based; offsets and ranges are zero-based byte offsets. Package
check events with a ``reason`` field are not diagnostics and are ignored.
"""

from __future__ import annotations

import json
import os
import shlex
import subprocess
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import TextIO

__all__ = [
    "Diagnostic",
    "DiagnosticParseError",
    "FixApplyError",
    "FixCommandError",
    "FixError",
    "FixFileError",
    "FixIt",
    "FixSummary",
    "Note",
    "apply_fixes",
    "fix",
    "parse_diagnostics",
    "run_check",
]

_DIAGNOSTIC_SEVERITIES = frozenset({"note", "warning", "error", "fatal"})
_DIAGNOSTIC_FIELDS = frozenset(
    {
        "id",
        "severity",
        "message",
        "file",
        "line",
        "column",
        "offset",
        "end_offset",
        "notes",
        "fix_its",
    }
)
_NOTE_FIELDS = frozenset({"file", "line", "column", "message"})
_FIX_IT_FIELDS = frozenset({"file", "line", "column", "start", "end", "replacement"})


class FixError(Exception):
    """Base class for fix failures."""


class DiagnosticParseError(FixError, ValueError):
    """A diagnostic stream did not match the JSON schema."""


class FixApplyError(FixError, ValueError):
    """A set of fix-its could not be applied safely."""


class FixFileError(FixError, OSError):
    """A source file could not be read or written."""


class FixCommandError(FixError):
    """The check command could not be started."""


@dataclass(frozen=True)
class Note:
    """A note attached to a diagnostic."""

    message: str
    file: str | None = None
    line: int | None = None
    column: int | None = None


@dataclass(frozen=True)
class FixIt:
    """One replacement in one file.

    ``start`` and ``end`` are byte offsets. ``line`` and ``column`` describe
    the start of the range and are carried for diagnostics and summaries.
    """

    file: str
    start: int
    end: int
    replacement: str
    line: int = 0
    column: int = 0

    def __post_init__(self) -> None:
        if not self.file:
            raise ValueError("fix-it file must not be empty")
        if self.start < 0 or self.end < self.start:
            raise ValueError(
                f"invalid fix-it range [{self.start}, {self.end}) in '{self.file}'"
            )
        if self.line < 0 or self.column < 0:
            raise ValueError("fix-it line and column must not be negative")


@dataclass
class Diagnostic:
    """One machine-readable compiler diagnostic."""

    id: str
    severity: str
    message: str
    file: str | None = None
    line: int | None = None
    column: int | None = None
    offset: int | None = None
    end_offset: int | None = None
    notes: list[Note] = field(default_factory=list)
    fix_its: list[FixIt] = field(default_factory=list)


@dataclass(frozen=True)
class FixSummary:
    """The result of :func:`fix`.

    ``iterations`` counts fix application rounds; the final check that reports
    no fix-its is not a round. ``applied_fixes`` counts unique fix-its whose
    ranges were applied, including replacements that leave the text unchanged.
    """

    changed_files: list[str]
    applied_fixes: int
    iterations: int
    remaining_diagnostics: list[Diagnostic]


def _invalid(line_number: int, detail: str) -> None:
    raise DiagnosticParseError(
        f"invalid diagnostic JSON on line {line_number}: {detail}"
    )


def _check_fields(
    record: dict, allowed: frozenset[str], line_number: int, where: str
) -> None:
    unknown = sorted(set(record) - allowed)
    if unknown:
        _invalid(line_number, f"{where} has unknown field '{unknown[0]}'")


def _string(
    record: dict,
    key: str,
    line_number: int,
    where: str,
    *,
    allow_empty: bool = False,
) -> str:
    value = record.get(key)
    if not isinstance(value, str) or (not allow_empty and not value):
        kind = "a string" if allow_empty else "a non-empty string"
        _invalid(line_number, f"{where}.{key} must be {kind}")
    return value


def _integer(
    record: dict,
    key: str,
    line_number: int,
    where: str,
    *,
    minimum: int,
) -> int:
    value = record.get(key)
    if isinstance(value, bool) or not isinstance(value, int):
        _invalid(line_number, f"{where}.{key} must be an integer")
    if value < minimum:
        _invalid(line_number, f"{where}.{key} must be at least {minimum}")
    return value


def _parse_location(
    record: dict,
    keys: tuple[str, ...],
    line_number: int,
    where: str,
) -> dict[str, str | int]:
    present = [key for key in keys if key in record]
    if not present:
        return {}
    if len(present) != len(keys):
        _invalid(
            line_number,
            f"{where} must include all of {', '.join(keys)} or none of them",
        )
    location: dict[str, str | int] = {
        "file": _string(record, "file", line_number, where),
        "line": _integer(record, "line", line_number, where, minimum=1),
        "column": _integer(record, "column", line_number, where, minimum=1),
    }
    return location


def _parse_note(value: object, line_number: int, index: int) -> Note:
    where = f"notes[{index}]"
    if not isinstance(value, dict):
        _invalid(line_number, f"{where} must be an object")
    _check_fields(value, _NOTE_FIELDS, line_number, where)
    message = _string(value, "message", line_number, where, allow_empty=True)
    location = _parse_location(value, ("file", "line", "column"), line_number, where)
    return Note(
        message=message,
        file=location.get("file"),
        line=location.get("line"),
        column=location.get("column"),
    )


def _parse_fix_it(value: object, line_number: int, index: int) -> FixIt:
    where = f"fix_its[{index}]"
    if not isinstance(value, dict):
        _invalid(line_number, f"{where} must be an object")
    _check_fields(value, _FIX_IT_FIELDS, line_number, where)
    file = _string(value, "file", line_number, where)
    line = _integer(value, "line", line_number, where, minimum=1)
    column = _integer(value, "column", line_number, where, minimum=1)
    start = _integer(value, "start", line_number, where, minimum=0)
    end = _integer(value, "end", line_number, where, minimum=0)
    if end < start:
        _invalid(line_number, f"{where}.end must not be before start")
    replacement = _string(value, "replacement", line_number, where, allow_empty=True)
    try:
        return FixIt(
            file=file,
            start=start,
            end=end,
            replacement=replacement,
            line=line,
            column=column,
        )
    except ValueError as error:
        _invalid(line_number, str(error))
        raise AssertionError("unreachable") from error


def _parse_diagnostic(record: dict, line_number: int) -> Diagnostic:
    where = "diagnostic"
    _check_fields(record, _DIAGNOSTIC_FIELDS, line_number, where)
    identifier = _string(record, "id", line_number, where)
    severity = _string(record, "severity", line_number, where)
    if severity not in _DIAGNOSTIC_SEVERITIES:
        allowed = ", ".join(sorted(_DIAGNOSTIC_SEVERITIES))
        _invalid(
            line_number,
            f"diagnostic.severity must be one of {allowed}, got '{severity}'",
        )
    message = _string(record, "message", line_number, where, allow_empty=True)
    location = _parse_location(
        record,
        ("file", "line", "column", "offset", "end_offset"),
        line_number,
        where,
    )
    if location:
        offset = _integer(record, "offset", line_number, where, minimum=0)
        end_offset = _integer(record, "end_offset", line_number, where, minimum=0)
        if end_offset < offset:
            _invalid(
                line_number,
                "diagnostic.end_offset must not be before offset",
            )
        location["offset"] = offset
        location["end_offset"] = end_offset

    notes_value = record.get("notes", [])
    if not isinstance(notes_value, list):
        _invalid(line_number, "diagnostic.notes must be an array")
    notes = [
        _parse_note(note, line_number, index) for index, note in enumerate(notes_value)
    ]

    fix_its_value = record.get("fix_its", [])
    if not isinstance(fix_its_value, list):
        _invalid(line_number, "diagnostic.fix_its must be an array")
    fix_its = [
        _parse_fix_it(fix_it, line_number, index)
        for index, fix_it in enumerate(fix_its_value)
    ]

    return Diagnostic(
        id=identifier,
        severity=severity,
        message=message,
        file=location.get("file"),
        line=location.get("line"),
        column=location.get("column"),
        offset=location.get("offset"),
        end_offset=location.get("end_offset"),
        notes=notes,
        fix_its=fix_its,
    )


def parse_diagnostics(
    stream: TextIO | Iterable[str] | str,
) -> list[Diagnostic]:
    """Read JSON diagnostic records from a text stream or line iterable.

    Blank lines are ignored. Every other line must be a JSON object that is
    either a package check event (it has a ``reason`` field) or a diagnostic
    matching the schema above. Malformed input raises
    :class:`DiagnosticParseError` with the offending line number.
    """
    if isinstance(stream, str):
        lines: Iterable[str] = stream.splitlines()
    elif hasattr(stream, "read"):
        lines = stream.read().splitlines()
    else:
        lines = stream

    diagnostics: list[Diagnostic] = []
    for line_number, raw_line in enumerate(lines, 1):
        line = raw_line.rstrip("\r\n")
        if not line.strip():
            continue
        try:
            record = json.loads(line)
        except json.JSONDecodeError as error:
            raise DiagnosticParseError(
                f"invalid diagnostic JSON on line {line_number}: {error.msg}"
            ) from error
        if not isinstance(record, dict):
            _invalid(line_number, "record must be a JSON object")
        if "reason" in record:
            continue
        diagnostics.append(_parse_diagnostic(record, line_number))
    return diagnostics


def _command_arguments(
    command: str | Sequence[str | os.PathLike[str]],
) -> list[str]:
    if isinstance(command, str):
        arguments = shlex.split(command)
    else:
        arguments = [os.fspath(argument) for argument in command]
    if not arguments:
        raise ValueError("check command must not be empty")
    return arguments


def run_check(
    command: str | Sequence[str | os.PathLike[str]],
    cwd: str | os.PathLike[str] | None,
) -> list[Diagnostic]:
    """Run a check command and return its JSON diagnostics.

    Both standard output and standard error are parsed. Output from a package
    check that is not a diagnostic (for example a ``build-finished`` event) is
    ignored. A command failure is not an error by itself: the diagnostics and
    the caller's fix-its decide what happens next.
    """
    arguments = _command_arguments(command)
    try:
        completed = subprocess.run(
            arguments,
            cwd=None if cwd is None else os.fspath(cwd),
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
    except OSError as error:
        raise FixCommandError(
            f"cannot run check command '{arguments[0]}': {error}"
        ) from error
    diagnostics = parse_diagnostics(completed.stdout)
    diagnostics.extend(parse_diagnostics(completed.stderr))
    return diagnostics


def _check_ranges(fixes: list[FixIt], file: str, size: int) -> None:
    for fix_it in fixes:
        if fix_it.end > size:
            raise FixApplyError(
                f"fix-it range [{fix_it.start}, {fix_it.end}) is out of range "
                f"for '{file}' ({size} bytes)"
            )


def _check_overlaps(fixes: list[FixIt], file: str) -> None:
    previous_start = -1
    previous_end = -1
    for fix_it in fixes:
        if fix_it.start < previous_end:
            raise FixApplyError(
                f"fix-it ranges overlap in '{file}': "
                f"[{previous_start}, {previous_end}) and "
                f"[{fix_it.start}, {fix_it.end})"
            )
        if fix_it.end > previous_end:
            previous_start = fix_it.start
            previous_end = fix_it.end


def _apply_fixes(
    fixes: Iterable[FixIt],
    root: Path,
    *,
    allow_overlaps: bool,
) -> tuple[list[str], int]:
    grouped: dict[str, list[FixIt]] = {}
    for fix_it in fixes:
        grouped.setdefault(fix_it.file, []).append(fix_it)

    updates: list[tuple[Path, str, bytes]] = []
    applied = 0
    for file_name in sorted(grouped):
        path = Path(file_name)
        if not path.is_absolute():
            path = root / path
        try:
            original = path.read_bytes()
        except OSError as error:
            raise FixFileError(f"cannot read fix-it file '{path}': {error}") from error

        _check_ranges(grouped[file_name], file_name, len(original))
        unique: dict[tuple[int, int, str], FixIt] = {}
        for fix_it in grouped[file_name]:
            unique.setdefault((fix_it.start, fix_it.end, fix_it.replacement), fix_it)
        ordered = sorted(
            unique.values(),
            key=lambda fix_it: (
                fix_it.start,
                fix_it.end,
                fix_it.replacement,
            ),
        )
        if not allow_overlaps:
            _check_overlaps(ordered, file_name)

        updated = original
        for fix_it in reversed(ordered):
            replacement = fix_it.replacement.encode("utf-8")
            updated = updated[: fix_it.start] + replacement + updated[fix_it.end :]
        applied += len(unique)
        if updated != original:
            updates.append((path, file_name, updated))

    changed: list[str] = []
    for path, file_name, contents in updates:
        try:
            path.write_bytes(contents)
        except OSError as error:
            raise FixFileError(f"cannot write fix-it file '{path}': {error}") from error
        changed.append(file_name)
    return changed, applied


def apply_fixes(
    fixes: Iterable[FixIt],
    *,
    allow_overlaps: bool = False,
) -> list[str]:
    """Apply fix-its and return the changed paths.

    Fix-its are grouped by file and applied from the end of the file so earlier
    byte offsets stay valid. Identical fix-its are applied once. Overlapping
    ranges are rejected unless ``allow_overlaps`` is true. Relative paths are
    resolved against the current working directory; use :func:`fix` to run a
    check in another directory. Nothing is written when the replacements leave
    a file unchanged.
    """
    changed, _ = _apply_fixes(fixes, Path.cwd(), allow_overlaps=allow_overlaps)
    return changed


def fix(
    command: str | Sequence[str | os.PathLike[str]],
    cwd: str | os.PathLike[str] | None,
    max_iterations: int = 10,
) -> FixSummary:
    """Repeatedly check, apply non-overlapping fix-its, and check again.

    The loop stops when a check reports no fix-its, or when applying the
    reported fix-its changes no file. Reaching ``max_iterations`` while fixes
    are still reported raises :class:`FixApplyError` instead of silently
    returning a partially fixed tree.
    """
    if (
        not isinstance(max_iterations, int)
        or isinstance(max_iterations, bool)
        or max_iterations < 1
    ):
        raise ValueError("max_iterations must be a positive integer")

    root = Path(cwd) if cwd is not None else Path.cwd()
    changed: list[str] = []
    applied = 0
    iterations = 0
    while True:
        diagnostics = run_check(command, cwd)
        pending = [
            fix_it for diagnostic in diagnostics for fix_it in diagnostic.fix_its
        ]
        if not pending:
            return FixSummary(
                changed_files=sorted(set(changed)),
                applied_fixes=applied,
                iterations=iterations,
                remaining_diagnostics=diagnostics,
            )
        if iterations >= max_iterations:
            raise FixApplyError(
                f"fix did not converge after {max_iterations} iterations"
            )
        changed_now, applied_now = _apply_fixes(pending, root, allow_overlaps=False)
        iterations += 1
        applied += applied_now
        changed.extend(path for path in changed_now if path not in changed)
        if not changed_now:
            return FixSummary(
                changed_files=sorted(set(changed)),
                applied_fixes=applied,
                iterations=iterations,
                remaining_diagnostics=diagnostics,
            )
