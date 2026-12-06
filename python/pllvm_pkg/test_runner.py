"""Run compiled pllvm test binaries with Cargo-style isolation.

A test binary implements a small process protocol:

* ``<binary> --list`` prints one test name per line. Ignored tests end in
  `` [ignored]``.
* ``<binary> --exact <name>`` runs exactly that test and exits with zero when
  it passes. Ignored tests run when they are named explicitly.

The runner starts one process per test so a crashing test cannot take its
neighbours down, and it uses a thread pool to keep several test processes in
flight. Discovery and selection are separate steps from execution: filter
names first, then hand the selected specs to :func:`run`.

Selection resolves the ignore policy. By default, ignored tests stay in the
selected list with their flag set, and :func:`run` reports them as ignored
without launching them. Passing ``ignored=True`` selects only ignored tests,
while ``include_ignored=True`` selects ignored and regular tests; both clear
the flag on the selected specs because the caller explicitly asked to run
them.
"""

from __future__ import annotations

import concurrent.futures
import json
import os
import random
import subprocess
import sys
import time
from collections.abc import Sequence
from dataclasses import dataclass
from typing import Literal, TextIO

__all__ = [
    "JSON_SCHEMA_VERSION",
    "TestResult",
    "TestRunnerError",
    "TestSpec",
    "TestSummary",
    "discover",
    "run",
    "select",
]

# Version of the object written by ``run(..., format="json")``. Consumers can
# reject unknown versions instead of silently misreading the records.
JSON_SCHEMA_VERSION = 1

_IGNORED_SUFFIX = " [ignored]"

TestStatus = Literal["passed", "failed", "ignored"]


class TestRunnerError(RuntimeError):
    """The test binary could not be listed or executed."""


@dataclass(frozen=True)
class TestSpec:
    """A test reported by ``<binary> --list``.

    ``ignored`` records that the binary marks the test as ignored. Selection
    for execution clears the flag, so ``run`` skips a spec only when the flag
    survived selection.
    """

    name: str
    ignored: bool = False

    def __post_init__(self) -> None:
        if not self.name or "\n" in self.name or "\r" in self.name:
            raise ValueError("test names must be non-empty single lines")


@dataclass(frozen=True)
class TestResult:
    """The outcome of one test process, or of a skipped ignored test."""

    name: str
    status: TestStatus
    exit_code: int | None
    duration: float
    stdout: str = ""
    stderr: str = ""


@dataclass(frozen=True)
class TestSummary:
    """Aggregate result of one :func:`run` call."""

    passed: int
    failed: int
    ignored: int
    exit_code: int
    results: list[TestResult]
    duration: float = 0.0
    seed: int | None = None


def discover(
    binary: str | os.PathLike[str],
    command_prefix: Sequence[str] = (),
    env: dict[str, str] | None = None,
) -> list[TestSpec]:
    """List the tests reported by ``binary --list``.

    ``command_prefix`` is prepended for cross-target runners. Raises
    :class:`TestRunnerError` when the binary cannot be executed or does not
    speak the listing protocol.
    """
    executable = os.fspath(binary)
    command = [*command_prefix, executable, "--list"]
    try:
        completed = subprocess.run(
            command,
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
            env=env,
        )
    except OSError as error:
        raise TestRunnerError(
            f"cannot run test binary '{executable}' with '--list': {error}"
        ) from error

    if completed.returncode != 0:
        message = (
            f"test binary '{executable}' does not implement the pllvm test "
            f"protocol: '--list' exited with status {completed.returncode}"
        )
        detail = _diagnostic(completed.stderr)
        if detail:
            message = f"{message}: {detail}"
        raise TestRunnerError(message)

    return _parse_listing(executable, completed.stdout)


def select(
    tests: Sequence[TestSpec],
    filters: Sequence[str] = (),
    exact: bool = False,
    skip_patterns: Sequence[str] = (),
    ignored: bool = False,
    include_ignored: bool = False,
) -> list[TestSpec]:
    """Return the tests matching the name and ignore policy.

    Filters are substrings by default and exact names when ``exact`` is true.
    Several filters are alternatives, and a test is dropped when any skip
    pattern is a substring of its name.

    With neither ignore flag, ignored tests are returned with ``ignored`` set
    so :func:`run` can report them as skipped. ``ignored`` selects only ignored
    tests and ``include_ignored`` selects both kinds; both clear the flag so
    the selected tests are executed.
    """
    if ignored and include_ignored:
        raise ValueError("ignored and include_ignored are mutually exclusive")

    selected: list[TestSpec] = []
    for test in tests:
        if filters and not any(
            test.name == pattern if exact else pattern in test.name
            for pattern in filters
        ):
            continue
        if any(pattern in test.name for pattern in skip_patterns):
            continue
        if ignored:
            if test.ignored:
                selected.append(TestSpec(test.name))
        elif include_ignored:
            selected.append(TestSpec(test.name))
        else:
            selected.append(test)
    return selected


def run(
    binary: str | os.PathLike[str],
    tests: Sequence[TestSpec],
    jobs: int | None = None,
    nocapture: bool = False,
    show_output: bool = False,
    fail_fast: bool = False,
    shuffle: bool = False,
    seed: int | None = None,
    format: str = "pretty",
    extra_args: Sequence[str] = (),
    command_prefix: Sequence[str] = (),
    env: dict[str, str] | None = None,
    *,
    stream: TextIO | None = None,
) -> TestSummary:
    """Execute the selected tests and return their aggregate result.

    Each test runs in its own process. Output is captured per test unless
    ``nocapture`` requests live streaming. Captured output is printed for
    failures, and for passing tests too when ``show_output`` is set. Ignored
    specs still carrying their flag are counted as ignored without running.

    ``format="pretty"`` writes human-readable progress and the summary.
    ``format="json"`` writes one JSON summary object to ``stream``; its
    ``schema_version`` field is :data:`JSON_SCHEMA_VERSION`.
    """
    if jobs is None:
        jobs = os.cpu_count() or 1
    if not isinstance(jobs, int) or isinstance(jobs, bool) or jobs < 1:
        raise ValueError("jobs must be a positive integer")
    if format not in ("pretty", "json"):
        raise ValueError("format must be 'pretty' or 'json'")
    if format == "json" and nocapture:
        raise ValueError("nocapture cannot be used with JSON output")

    output = sys.stdout if stream is None else stream
    ordered = list(tests)
    actual_seed: int | None = None
    if shuffle:
        actual_seed = (
            seed if seed is not None else random.SystemRandom().randrange(2**63)
        )
        random.Random(actual_seed).shuffle(ordered)

    if format == "pretty":
        noun = "test" if len(ordered) == 1 else "tests"
        output.write(f"running {len(ordered)} {noun}\n")
        output.flush()

    started = time.monotonic()
    results = _execute_all(
        binary,
        ordered,
        jobs,
        nocapture,
        fail_fast,
        extra_args,
        command_prefix,
        env,
    )
    duration = time.monotonic() - started
    passed = sum(result.status == "passed" for result in results)
    failed = sum(result.status == "failed" for result in results)
    ignored_count = sum(result.status == "ignored" for result in results)
    summary = TestSummary(
        passed=passed,
        failed=failed,
        ignored=ignored_count,
        exit_code=1 if failed else 0,
        results=results,
        duration=duration,
        seed=actual_seed,
    )

    if format == "json":
        _write_json(output, summary, show_output=show_output)
    else:
        _write_pretty(output, summary, show_output=show_output, nocapture=nocapture)
    output.flush()
    return summary


def _parse_listing(executable: str, listing: str) -> list[TestSpec]:
    specs: list[TestSpec] = []
    seen: set[str] = set()
    for number, line in enumerate(listing.splitlines(), start=1):
        if not line.strip():
            raise TestRunnerError(
                f"test binary '{executable}' does not implement the pllvm test "
                f"protocol: '--list' printed a blank line at position {number}"
            )
        ignored = line.endswith(_IGNORED_SUFFIX)
        name = line[: -len(_IGNORED_SUFFIX)] if ignored else line
        if not name.strip():
            raise TestRunnerError(
                f"test binary '{executable}' does not implement the pllvm test "
                f"protocol: '--list' printed an empty test name at position "
                f"{number}"
            )
        if name in seen:
            raise TestRunnerError(
                f"test binary '{executable}' does not implement the pllvm test "
                f"protocol: '--list' listed test '{name}' more than once"
            )
        seen.add(name)
        specs.append(TestSpec(name, ignored))
    return specs


def _diagnostic(stderr: str) -> str:
    lines = [line.strip() for line in stderr.splitlines() if line.strip()]
    return lines[-1] if lines else ""


def _execute_all(
    binary: str | os.PathLike[str],
    tests: Sequence[TestSpec],
    jobs: int,
    nocapture: bool,
    fail_fast: bool,
    extra_args: Sequence[str] = (),
    command_prefix: Sequence[str] = (),
    env: dict[str, str] | None = None,
) -> list[TestResult]:
    results: list[TestResult | None] = [None] * len(tests)
    runnable: list[tuple[int, TestSpec]] = []
    for index, test in enumerate(tests):
        if test.ignored:
            results[index] = TestResult(
                name=test.name,
                status="ignored",
                exit_code=None,
                duration=0.0,
            )
        else:
            runnable.append((index, test))

    if not runnable:
        return [result for result in results if result is not None]

    next_test = 0
    pending: dict[concurrent.futures.Future[TestResult], int] = {}
    stopped = False
    workers = min(jobs, len(runnable))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as executor:

        def submit_next() -> bool:
            nonlocal next_test
            if next_test >= len(runnable):
                return False
            index, test = runnable[next_test]
            next_test += 1
            future = executor.submit(
                _execute_test,
                binary,
                test,
                nocapture,
                extra_args,
                command_prefix,
                env,
            )
            pending[future] = index
            return True

        while len(pending) < workers and submit_next():
            pass

        while pending:
            done, _ = concurrent.futures.wait(
                pending, return_when=concurrent.futures.FIRST_COMPLETED
            )
            failed_here = False
            for future in done:
                index = pending.pop(future)
                result = future.result()
                results[index] = result
                if result.status == "failed":
                    failed_here = True
            if fail_fast and failed_here:
                stopped = True
            if stopped:
                continue
            while len(pending) < workers and submit_next():
                pass

    return [result for result in results if result is not None]


def _execute_test(
    binary: str | os.PathLike[str],
    test: TestSpec,
    nocapture: bool,
    extra_args: Sequence[str] = (),
    command_prefix: Sequence[str] = (),
    env: dict[str, str] | None = None,
) -> TestResult:
    executable = os.fspath(binary)
    command = [*command_prefix, executable, "--exact", test.name, *extra_args]
    started = time.monotonic()
    try:
        if nocapture:
            completed = subprocess.run(command, check=False, env=env)
            stdout = ""
            stderr = ""
        else:
            completed = subprocess.run(
                command,
                capture_output=True,
                text=True,
                errors="replace",
                check=False,
                env=env,
            )
            stdout = completed.stdout
            stderr = completed.stderr
    except OSError as error:
        raise TestRunnerError(
            f"cannot run test '{test.name}' with test binary '{executable}': {error}"
        ) from error
    return TestResult(
        name=test.name,
        status="passed" if completed.returncode == 0 else "failed",
        exit_code=completed.returncode,
        duration=time.monotonic() - started,
        stdout=stdout,
        stderr=stderr,
    )


def _write_pretty(
    stream: TextIO,
    summary: TestSummary,
    *,
    show_output: bool,
    nocapture: bool,
) -> None:
    for result in summary.results:
        if result.status == "passed":
            status = "ok"
        elif result.status == "failed":
            status = "FAILED"
        else:
            status = "ignored"
        stream.write(f"test {result.name} ... {status}\n")

    if not nocapture:
        for result in summary.results:
            visible = result.status == "failed" or (
                show_output and result.status == "passed"
            )
            if not visible:
                continue
            for label, text in (("stdout", result.stdout), ("stderr", result.stderr)):
                if not text:
                    continue
                stream.write(f"---- {result.name} {label} ----\n")
                stream.write(text)
                if not text.endswith("\n"):
                    stream.write("\n")

    if summary.failed:
        stream.write("\nfailures:\n")
        for result in summary.results:
            if result.status == "failed":
                stream.write(f"    {result.name}\n")

    status = "ok" if summary.exit_code == 0 else "FAILED"
    stream.write(
        f"\ntest result: {status}. {summary.passed} passed; "
        f"{summary.failed} failed; {summary.ignored} ignored; "
        f"finished in {summary.duration:.2f}s\n"
    )


def _write_json(stream: TextIO, summary: TestSummary, *, show_output: bool) -> None:
    records: list[dict[str, object]] = []
    for result in summary.results:
        visible = result.status == "failed" or (
            show_output and result.status == "passed"
        )
        records.append(
            {
                "name": result.name,
                "status": result.status,
                "exit_code": result.exit_code,
                "duration": result.duration,
                "stdout": result.stdout if visible else "",
                "stderr": result.stderr if visible else "",
            }
        )
    payload: dict[str, object] = {
        "schema_version": JSON_SCHEMA_VERSION,
        "passed": summary.passed,
        "failed": summary.failed,
        "ignored": summary.ignored,
        "exit_code": summary.exit_code,
        "duration": summary.duration,
        "seed": summary.seed,
        "results": records,
    }
    json.dump(payload, stream, ensure_ascii=False, sort_keys=True)
    stream.write("\n")
