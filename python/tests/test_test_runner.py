from __future__ import annotations

import json
import os
import random
import sys
from io import StringIO
from pathlib import Path

import pytest

from pllvm_pkg.test_runner import JSON_SCHEMA_VERSION, discover, run, select
from pllvm_pkg.test_runner import TestRunnerError as RunnerError
from pllvm_pkg.test_runner import TestSpec as Spec

FAKE_BINARY = """\
import os
import signal
import sys
import time
from pathlib import Path

TESTS = [
    "pass",
    "fail",
    "ignored [ignored]",
    "crash",
    "output-ok",
    "output-fail",
    "barrier-1",
    "barrier-2",
    "barrier-3",
    "barrier-4",
]


def log(name):
    path = os.environ.get("PLLVM_FAKE_LOG")
    if path:
        with open(path, "a", encoding="utf-8") as stream:
            stream.write(name + "\\n")


def wait_for_barrier(name):
    root = Path(os.environ["PLLVM_FAKE_BARRIER_DIR"])
    root.mkdir(parents=True, exist_ok=True)
    (root / name).write_text("", encoding="utf-8")
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if len(list(root.iterdir())) >= 4:
            return 0
        time.sleep(0.01)
    print(f"{name} timed out waiting for the barrier", file=sys.stderr)
    return 1


def run_test(name):
    log(name)
    if name == "fail":
        print("fail stdout")
        print("fail stderr", file=sys.stderr)
        return 1
    if name == "output-fail":
        print("bad stdout")
        print("bad stderr", file=sys.stderr)
        return 1
    if name == "output-ok":
        print("ok stdout")
        print("ok stderr", file=sys.stderr)
        return 0
    if name == "ignored":
        print("ignored test ran")
        return 0
    if name == "crash":
        if hasattr(signal, "SIGKILL"):
            os.kill(os.getpid(), signal.SIGKILL)
        os._exit(9)
    if name.startswith("barrier-"):
        return wait_for_barrier(name)
    return 0


def main():
    args = sys.argv[1:]
    if args == ["--list"]:
        for test in TESTS:
            print(test)
        return 0
    if len(args) == 2 and args[0] == "--exact":
        return run_test(args[1])
    print(f"unsupported arguments: {args}", file=sys.stderr)
    return 2


raise SystemExit(main())
"""


def _install_executable(path: Path, body: str) -> Path:
    path.write_text(f"#!{sys.executable}\n{body}", encoding="utf-8")
    path.chmod(0o755)
    return path


@pytest.fixture
def fake_binary(tmp_path: Path) -> Path:
    return _install_executable(tmp_path / "fake-tests", FAKE_BINARY)


def _names(tests: list[Spec]) -> list[str]:
    return [test.name for test in tests]


def test_discover_parses_names_and_ignored_marker(fake_binary: Path):
    assert discover(fake_binary) == [
        Spec("pass"),
        Spec("fail"),
        Spec("ignored", ignored=True),
        Spec("crash"),
        Spec("output-ok"),
        Spec("output-fail"),
        Spec("barrier-1"),
        Spec("barrier-2"),
        Spec("barrier-3"),
        Spec("barrier-4"),
    ]


def test_discover_accepts_an_empty_test_list(tmp_path: Path):
    binary = _install_executable(tmp_path / "empty-tests", "raise SystemExit(0)\n")
    assert discover(binary) == []


def test_select_filters_exactly_and_by_substring(fake_binary: Path):
    tests = discover(fake_binary)
    assert _names(select(tests, ["output"])) == ["output-ok", "output-fail"]
    assert _names(select(tests, ["output"], exact=True)) == []
    assert _names(select(tests, ["output-ok"], exact=True)) == ["output-ok"]
    assert _names(select(tests, ["pass", "output-fail"])) == [
        "pass",
        "output-fail",
    ]
    assert _names(select(tests, [], skip_patterns=["barrier"])) == [
        "pass",
        "fail",
        "ignored",
        "crash",
        "output-ok",
        "output-fail",
    ]
    assert _names(select(tests, ["output"], skip_patterns=["fail"])) == ["output-ok"]


def test_select_keeps_ignored_tests_for_reporting(fake_binary: Path):
    tests = discover(fake_binary)
    assert select(tests, ["ignored"], exact=True) == [Spec("ignored", True)]
    with pytest.raises(ValueError, match="mutually exclusive"):
        select(tests, ignored=True, include_ignored=True)


def test_ignored_tests_are_skipped_unless_selected(fake_binary: Path):
    tests = discover(fake_binary)
    selected = select(tests, ["ignored"], exact=True)
    summary = run(fake_binary, selected, jobs=1, stream=StringIO())
    assert summary.passed == 0
    assert summary.failed == 0
    assert summary.ignored == 1
    assert summary.exit_code == 0
    assert summary.results[0].status == "ignored"
    assert summary.results[0].exit_code is None

    only_ignored = select(tests, ignored=True)
    assert only_ignored == [Spec("ignored")]
    summary = run(fake_binary, only_ignored, jobs=1, stream=StringIO())
    assert summary.passed == 1
    assert summary.ignored == 0
    assert summary.results[0].stdout == "ignored test ran\n"

    with_ignored = select(tests, ["pass", "ignored"], exact=True, include_ignored=True)
    assert with_ignored == [Spec("pass"), Spec("ignored")]
    summary = run(fake_binary, with_ignored, jobs=1, stream=StringIO())
    assert summary.passed == 2
    assert summary.ignored == 0


def test_parallel_execution_uses_separate_processes(
    fake_binary: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    barrier_dir = tmp_path / "barriers"
    monkeypatch.setenv("PLLVM_FAKE_BARRIER_DIR", str(barrier_dir))
    tests = [Spec(f"barrier-{index}") for index in range(1, 5)]
    summary = run(fake_binary, tests, jobs=4, stream=StringIO())
    assert summary.passed == 4
    assert summary.failed == 0
    assert summary.exit_code == 0
    assert len(list(barrier_dir.iterdir())) == 4


def test_failure_and_crash_do_not_abort_other_tests(fake_binary: Path):
    tests = [
        Spec("pass"),
        Spec("fail"),
        Spec("crash"),
        Spec("output-ok"),
    ]
    summary = run(fake_binary, tests, jobs=4, stream=StringIO())
    assert summary.passed == 2
    assert summary.failed == 2
    assert summary.exit_code == 1
    assert [result.status for result in summary.results] == [
        "passed",
        "failed",
        "failed",
        "passed",
    ]
    assert summary.results[1].exit_code == 1
    assert summary.results[2].exit_code not in (None, 0)


def test_run_captures_output_per_test(fake_binary: Path):
    stream = StringIO()
    tests = [Spec("output-ok"), Spec("output-fail")]
    summary = run(fake_binary, tests, jobs=1, stream=stream)
    assert summary.results[0].stdout == "ok stdout\n"
    assert summary.results[0].stderr == "ok stderr\n"
    assert summary.results[1].stdout == "bad stdout\n"
    assert summary.results[1].stderr == "bad stderr\n"
    text = stream.getvalue()
    assert "test output-ok ... ok" in text
    assert "test output-fail ... FAILED" in text
    assert "ok stdout" not in text
    assert "bad stdout" in text
    assert "bad stderr" in text
    assert "test result: FAILED. 1 passed; 1 failed; 0 ignored" in text


def test_show_output_includes_passing_tests(fake_binary: Path):
    stream = StringIO()
    summary = run(
        fake_binary,
        [Spec("output-ok")],
        jobs=1,
        show_output=True,
        stream=stream,
    )
    assert summary.passed == 1
    text = stream.getvalue()
    assert "ok stdout" in text
    assert "ok stderr" in text


def test_pretty_summary_reports_counts_and_failures(fake_binary: Path):
    stream = StringIO()
    summary = run(
        fake_binary,
        [Spec("pass"), Spec("fail"), Spec("ignored", ignored=True)],
        jobs=2,
        stream=stream,
    )
    assert summary.passed == 1
    assert summary.failed == 1
    assert summary.ignored == 1
    text = stream.getvalue()
    assert "running 3 tests" in text
    assert "test pass ... ok" in text
    assert "test fail ... FAILED" in text
    assert "test ignored ... ignored" in text
    assert "failures:\n    fail\n" in text
    assert "test result: FAILED. 1 passed; 1 failed; 1 ignored; finished in" in text


def test_nocapture_streams_output_and_leaves_results_empty(
    fake_binary: Path, capfd: pytest.CaptureFixture[str]
):
    summary = run(
        fake_binary,
        [Spec("output-ok")],
        jobs=1,
        nocapture=True,
        stream=StringIO(),
    )
    captured = capfd.readouterr()
    assert "ok stdout" in captured.out
    assert "ok stderr" in captured.err
    assert summary.passed == 1
    assert summary.results[0].stdout == ""
    assert summary.results[0].stderr == ""


def test_fail_fast_stops_scheduling_new_tests(
    fake_binary: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    log = tmp_path / "fail-fast.log"
    monkeypatch.setenv("PLLVM_FAKE_LOG", str(log))
    tests = [Spec("first"), Spec("fail"), Spec("later")]
    summary = run(
        fake_binary,
        tests,
        jobs=1,
        fail_fast=True,
        stream=StringIO(),
    )
    assert [result.name for result in summary.results] == ["first", "fail"]
    assert summary.passed == 1
    assert summary.failed == 1
    assert log.read_text(encoding="utf-8").splitlines() == ["first", "fail"]

    all_log = tmp_path / "all.log"
    monkeypatch.setenv("PLLVM_FAKE_LOG", str(all_log))
    summary = run(
        fake_binary,
        tests,
        jobs=1,
        fail_fast=False,
        stream=StringIO(),
    )
    assert [result.name for result in summary.results] == [
        "first",
        "fail",
        "later",
    ]
    assert summary.passed == 2
    assert summary.failed == 1
    assert all_log.read_text(encoding="utf-8").splitlines() == [
        "first",
        "fail",
        "later",
    ]


def test_shuffle_is_deterministic_with_a_seed(fake_binary: Path):
    tests = [Spec(f"test-{index:02}") for index in range(20)]
    expected = _names(tests)
    random.Random(1234).shuffle(expected)

    first = run(
        fake_binary,
        tests,
        jobs=4,
        shuffle=True,
        seed=1234,
        stream=StringIO(),
    )
    second = run(
        fake_binary,
        tests,
        jobs=4,
        shuffle=True,
        seed=1234,
        stream=StringIO(),
    )
    assert [result.name for result in first.results] == expected
    assert [result.name for result in second.results] == expected
    assert first.seed == 1234
    assert second.seed == 1234

    unshuffled = run(
        fake_binary,
        tests,
        jobs=1,
        shuffle=False,
        seed=1234,
        stream=StringIO(),
    )
    assert [result.name for result in unshuffled.results] == _names(tests)
    assert unshuffled.seed is None


def test_json_output_has_a_stable_summary_shape(fake_binary: Path):
    stream = StringIO()
    tests = [
        Spec("output-ok"),
        Spec("output-fail"),
        Spec("ignored", ignored=True),
    ]
    summary = run(fake_binary, tests, jobs=2, format="json", stream=stream)
    payload = json.loads(stream.getvalue())
    assert payload["schema_version"] == JSON_SCHEMA_VERSION
    assert payload["passed"] == 1
    assert payload["failed"] == 1
    assert payload["ignored"] == 1
    assert payload["exit_code"] == 1
    assert payload["seed"] is None
    assert summary.passed == 1
    assert summary.failed == 1
    assert summary.ignored == 1

    records = {record["name"]: record for record in payload["results"]}
    assert records["output-ok"]["status"] == "passed"
    assert records["output-ok"]["stdout"] == ""
    assert records["output-ok"]["stderr"] == ""
    assert records["output-fail"]["status"] == "failed"
    assert records["output-fail"]["stdout"] == "bad stdout\n"
    assert records["output-fail"]["stderr"] == "bad stderr\n"
    assert records["ignored"]["status"] == "ignored"
    assert records["ignored"]["exit_code"] is None

    # JSON formatting does not discard the captured output from the API.
    assert summary.results[0].stdout == "ok stdout\n"


def test_json_show_output_includes_passing_output(fake_binary: Path):
    stream = StringIO()
    run(
        fake_binary,
        [Spec("output-ok")],
        jobs=1,
        show_output=True,
        format="json",
        stream=stream,
    )
    payload = json.loads(stream.getvalue())
    record = payload["results"][0]
    assert record["stdout"] == "ok stdout\n"
    assert record["stderr"] == "ok stderr\n"


def test_invalid_run_options(fake_binary: Path):
    with pytest.raises(ValueError, match="positive integer"):
        run(fake_binary, [], jobs=0, stream=StringIO())
    with pytest.raises(ValueError, match="format must be"):
        run(fake_binary, [], format="xml", stream=StringIO())
    with pytest.raises(ValueError, match="nocapture cannot"):
        run(fake_binary, [], nocapture=True, format="json", stream=StringIO())


def test_discover_reports_a_missing_binary(tmp_path: Path):
    with pytest.raises(RunnerError, match="--list"):
        discover(tmp_path / "missing-tests")


def test_discover_reports_a_listing_failure(tmp_path: Path):
    binary = _install_executable(
        tmp_path / "failing-list",
        'import sys\nprint("no protocol here", file=sys.stderr)\nsys.exit(3)\n',
    )
    with pytest.raises(RunnerError, match="exited with status 3") as info:
        discover(binary)
    assert "no protocol here" in str(info.value)


def test_discover_rejects_malformed_listings(tmp_path: Path):
    blank = _install_executable(tmp_path / "blank-list", "print()\n")
    with pytest.raises(RunnerError, match="blank line"):
        discover(blank)

    duplicate = _install_executable(
        tmp_path / "duplicate-list", 'print("dup")\nprint("dup")\n'
    )
    with pytest.raises(RunnerError, match="more than once"):
        discover(duplicate)

    empty_name = _install_executable(tmp_path / "empty-name", 'print(" [ignored]")\n')
    with pytest.raises(RunnerError, match="empty test name"):
        discover(empty_name)


def test_run_reports_a_missing_binary(tmp_path: Path):
    with pytest.raises(RunnerError, match="cannot run test 'pass'"):
        run(tmp_path / "missing-tests", [Spec("pass")], stream=StringIO())


def test_test_spec_rejects_invalid_names():
    with pytest.raises(ValueError, match="non-empty"):
        Spec("")
    with pytest.raises(ValueError, match="single lines"):
        Spec("bad\nname")


def test_run_with_no_tests(fake_binary: Path):
    summary = run(fake_binary, [], jobs=1, stream=StringIO())
    assert summary.passed == 0
    assert summary.failed == 0
    assert summary.ignored == 0
    assert summary.exit_code == 0
    assert summary.results == []
    assert summary.duration >= 0.0


def test_run_forwards_command_prefix_and_environment(fake_binary: Path, tmp_path):
    log = tmp_path / "prefix.log"
    prefix = [
        sys.executable,
        "-c",
        "import os, sys; os.execv(sys.argv[1], sys.argv[1:])",
    ]
    environment = {**os.environ, "PLLVM_FAKE_LOG": str(log)}
    tests = discover(fake_binary, command_prefix=prefix, env=environment)
    summary = run(
        fake_binary,
        select(tests, filters=["pass"], exact=True),
        jobs=1,
        command_prefix=prefix,
        env=environment,
        stream=StringIO(),
    )
    assert summary.passed == 1
    assert log.read_text(encoding="utf-8") == "pass\n"
