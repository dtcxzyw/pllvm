import json
import subprocess
from pathlib import Path

import pytest

from pllvm_pkg import cli, config

SOURCE = "define i32 @main() {\nentry:\n  ret i32 0\n}\n"


class Result:
    def __init__(self, returncode=0, stdout=""):
        self.returncode = returncode
        self.stdout = stdout


@pytest.fixture(autouse=True)
def isolated_home(tmp_path, monkeypatch):
    home = tmp_path / "home"
    home.mkdir()
    monkeypatch.setenv("PLLVM_HOME", str(home))
    config.reset_active_config()
    yield
    config.reset_active_config()


def write_config(root: Path, text: str) -> Path:
    directory = root / ".pllvm"
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / "config.toml"
    path.write_text(text)
    return path


def make_package(root: Path, name: str = "pkg", extra: str = "") -> Path:
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(SOURCE)
    (root / "pllvm.toml").write_text(
        f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        f'[[bin]]\nname = "{name}"\npath = "src/main.pll"\n' + extra
    )
    return root


def make_library(root: Path, name: str = "pkg") -> Path:
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text(SOURCE)
    (root / "pllvm.toml").write_text(
        f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        f'[lib]\nname = "{name}"\npath = "src/lib.pll"\n'
        'crate-type = ["staticlib"]\n'
    )
    return root


def fake_compiler(monkeypatch, calls):
    def run(command, cwd=None, env=None, **kwargs):
        command = [str(item) for item in command]
        calls.append(command)
        if "-dumpmachine" in command:
            return Result(stdout="x86_64-test-linux-gnu")
        if command[0] == "fake-ar":
            Path(command[2]).write_text("archive")
            return Result()
        if "--module-path" in command and "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("output")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "main.h").write_text("/* header */\n")
        return Result()

    monkeypatch.setattr(subprocess, "run", run)


def test_discovery_merges_home_and_ancestors(tmp_path, monkeypatch):
    home = tmp_path / "home"
    (home / "config.toml").write_text(
        '[build]\njobs = 1\ntarget = "home-target"\n'
        '[target.home-target]\nrunner = "home-runner"\n'
    )
    project = tmp_path / "project"
    project.mkdir()
    write_config(
        project,
        '[build]\njobs = 2\ncompile-flags = ["-O1"]\n'
        '[env]\nGREETING = "hello"\n'
        '[alias]\nb = "build"\n',
    )
    nested = project / "crates" / "app"
    nested.mkdir(parents=True)
    write_config(nested, '[build]\njobs = 4\ncompile-flags = "-g"\n')

    loaded = config.load_config(
        nested, env={"PLLVM_HOME": str(home), "HOME": str(tmp_path)}
    )
    assert loaded.jobs == 4
    assert loaded.target == "home-target"
    assert loaded.compile_flags == ("-O1", "-g")
    assert loaded.aliases == {"b": "build"}
    assert loaded.env["GREETING"].value == "hello"
    assert loaded.loaded_files[-1] == nested / ".pllvm" / "config.toml"
    assert loaded.loaded_files[0] == home / "config.toml"
    assert config.target_settings(loaded, "home-target").runner == ("home-runner",)


def test_environment_and_cli_overrides(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    write_config(
        tmp_path,
        "[build]\n"
        'target-dir = "file-out"\n'
        "jobs = 1\n"
        'target = "file-target"\n'
        '[term]\ncolor = "always"\n',
    )
    environment = {
        "PLLVM_HOME": str(tmp_path / "home"),
        "PLLVM_TARGET_DIR": str(tmp_path / "env-out"),
        "PLLVM_JOBS": "5",
        "PLLVM_TARGET": "env-target",
        "PLLVM_COLOR": "never",
        "PLLVM_OFFLINE": "true",
    }
    loaded = config.load_config(tmp_path, env=environment)
    assert loaded.target_dir == (tmp_path / "env-out").resolve()
    assert loaded.jobs == 5
    assert loaded.target == "env-target"
    assert loaded.color == "never"
    assert loaded.offline is True

    loaded = config.load_config(
        tmp_path,
        ["build.jobs=7", "build.target-dir='cli-out'", 'term.color="auto"'],
        environment,
    )
    assert loaded.jobs == 7
    assert loaded.target_dir == (tmp_path / "cli-out").resolve()
    assert loaded.color == "auto"


def test_config_paths_are_relative_to_package_root(tmp_path):
    root = tmp_path / "pkg"
    root.mkdir()
    write_config(
        root,
        '[build]\ntarget-dir = "artifacts"\n'
        '[env]\nDATA = { value = "share", relative = true }\n',
    )
    loaded = config.load_config(root, env={"PLLVM_HOME": str(tmp_path / "home")})
    assert loaded.target_dir == root / "artifacts"
    assert loaded.env["DATA"].directory == root


def test_env_interpolation_force_and_relative(tmp_path):
    root = tmp_path / "pkg"
    root.mkdir()
    write_config(
        root,
        "[env]\n"
        'GREETING = "hello ${NAME}"\n'
        'DOLLAR = "cost $$5"\n'
        'FORCED = { value = "forced", force = true }\n'
        'RELATIVE = { value = "data", relative = true }\n'
        'UNFORCED = "plain"\n',
    )
    loaded = config.load_config(
        root,
        env={"PLLVM_HOME": str(tmp_path / "home"), "NAME": "world"},
    )
    assert loaded.env["GREETING"].value == "hello world"
    assert loaded.env["DOLLAR"].value == "cost $5"
    applied = config.apply_environment(
        {"UNFORCED": "existing", "FORCED": "existing"},
        loaded,
        process={"UNFORCED": "existing", "FORCED": "existing"},
    )
    assert applied["GREETING"] == "hello world"
    assert applied["UNFORCED"] == "existing"
    assert applied["FORCED"] == "forced"
    assert applied["RELATIVE"] == str(root / "data")


def test_env_interpolation_requires_defined_variable(tmp_path):
    root = tmp_path / "pkg"
    root.mkdir()
    write_config(root, '[env]\nVALUE = "hello ${MISSING}"\n')
    with pytest.raises(SystemExit, match="MISSING"):
        config.load_config(root, env={"PLLVM_HOME": str(tmp_path / "home")})


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("[build]\nunknown = 1\n", "unknown \\[build\\] key"),
        ('[build]\njobs = "many"\n', "must be an integer"),
        ("[build]\njobs = 0\n", "at least 1"),
        ("[build]\ntarget-dir = 1\n", "must be a string"),
        ("[target.t]\nunknown = 1\n", "unknown \\[target.t\\] key"),
        ("[target.t]\nrunner = 1\n", "must be a string"),
        ('[env]\nVALUE = { value = "x", wat = true }\n', "unknown \\[env\\] key"),
        ("[env]\nVALUE = 1\n", "must be a string or a table"),
        ("[env]\nVALUE = { force = true }\n", "missing 'value'"),
        ("[net]\nunknown = true\n", "unknown \\[net\\] key"),
        ('[term]\ncolor = "sometimes"\n', "invalid term.color"),
        ('[term]\nverbose = "yes"\n', "must be a boolean"),
        ('[alias]\nalias = "build"\n', "cannot be aliased"),
        ('[alias]\nb = ["build"]\n', "must be a string"),
    ],
)
def test_config_rejects_invalid_input(tmp_path, text, message):
    root = tmp_path / "pkg"
    root.mkdir()
    write_config(root, text)
    with pytest.raises(SystemExit, match=message):
        config.load_config(root, env={"PLLVM_HOME": str(tmp_path / "home")})


def test_alias_expansion_and_cycles(tmp_path, monkeypatch):
    root = tmp_path / "pkg"
    root.mkdir()
    write_config(
        root,
        '[alias]\nb = "build --release"\n'
        'bb = "b --bin tool"\n'
        'bp = "pllvm build --release"\n'
        'cycle-a = "cycle-b"\n'
        'cycle-b = "cycle-a"\n',
    )
    monkeypatch.chdir(root)
    calls = []
    monkeypatch.setattr(
        cli,
        "command_build",
        lambda args: calls.append(args) or 0,
    )
    assert cli.main(["bb", "--quiet"]) == 0
    assert calls[-1].release is True
    assert calls[-1].bin == "tool"
    assert cli.main(["bp", "--quiet"]) == 0
    assert calls[-1].release is True
    assert calls[-1].bin is None
    with pytest.raises(SystemExit, match="alias cycle"):
        cli.main(["cycle-a"])


def test_locked_requires_existing_lockfile(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(root)
    with pytest.raises(SystemExit, match=r"requires pllvm\.lock"):
        cli.main(["build", "--locked"])


def test_locked_rejects_stale_lockfile(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    dependency = make_package(tmp_path / "dep", "dep")
    monkeypatch.chdir(root)
    document = cli.load_manifest(root / "pllvm.toml")
    cli.write_lockfile(root, document, offline=True)
    (root / "pllvm.toml").write_text(
        (root / "pllvm.toml").read_text()
        + '[dependencies]\ndep = { path = "../dep" }\n'
    )
    assert dependency.exists()
    with pytest.raises(SystemExit, match=r"pllvm\.lock"):
        cli.main(["build", "--locked"])


def test_frozen_implies_locked_and_offline(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(root)
    document = cli.load_manifest(root / "pllvm.toml")
    cli.write_lockfile(root, document, offline=True)
    captured = {}

    def fake_build(args):
        captured.update(vars(args))
        return 0

    monkeypatch.setattr(cli, "command_build", fake_build)
    assert cli.main(["build", "--frozen", "--quiet"]) == 0
    assert captured["locked"] is True
    assert captured["frozen"] is True
    assert captured["offline"] is True


def test_net_offline_config_applies(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    write_config(root, "[net]\noffline = true\n")
    monkeypatch.chdir(root)
    captured = {}

    def fake_build(args):
        captured.update(vars(args))
        return 0

    monkeypatch.setattr(cli, "command_build", fake_build)
    assert cli.main(["build", "--quiet"]) == 0
    assert captured["offline"] is True


def test_manifest_path_locates_package(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(tmp_path)
    calls = []
    fake_compiler(monkeypatch, calls)
    assert cli.main(["build", "--manifest-path", str(root / "pllvm.toml")]) == 0
    assert (root / "build" / "dev" / "pkg").is_file()


def test_target_dir_precedence(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    write_config(root, '[build]\ntarget-dir = "configured"\n')
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)

    assert cli.main(["build", "--quiet"]) == 0
    assert (root / "configured" / "dev" / "pkg").is_file()

    assert cli.main(["build", "--quiet", "--target-dir", "cli"]) == 0
    assert (root / "cli" / "dev" / "pkg").is_file()

    environment_dir = tmp_path / "environment"
    monkeypatch.setenv("PLLVM_TARGET_DIR", str(environment_dir))
    assert cli.main(["build", "--quiet"]) == 0
    assert (environment_dir / "dev" / "pkg").is_file()


def test_build_target_default_and_override(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    write_config(
        root,
        "[build]\n"
        'target = "config-target"\n'
        "[target.config-target]\n"
        'compile-flags = ["-Dconfig-target"]\n'
        'linker = "config-linker"\n'
        "[target.cli-target]\n"
        'compile-flags = ["-Dcli-target"]\n'
        'linker = "cli-linker"\n',
    )
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)

    assert cli.main(["build", "--quiet"]) == 0
    assert (root / "build" / "dev" / "config-target" / "pkg").is_file()
    compiler_calls = [call for call in calls if "--module-path" in call]
    assert compiler_calls
    assert all("-Dconfig-target" in call for call in compiler_calls)
    assert any(
        "--link-arg" in call and "--ld-path=config-linker" in call
        for call in compiler_calls
    )

    calls.clear()
    assert cli.main(["build", "--quiet", "--target", "cli-target"]) == 0
    assert (root / "build" / "dev" / "cli-target" / "pkg").is_file()
    compiler_calls = [call for call in calls if "--module-path" in call]
    assert all("-Dcli-target" in call for call in compiler_calls)
    assert all("-Dconfig-target" not in call for call in compiler_calls)


def test_target_ar_builds_static_archive(tmp_path, monkeypatch):
    root = make_library(tmp_path / "pkg")
    write_config(
        root,
        '[build]\ntarget = "test-target"\n[target.test-target]\nar = "fake-ar"\n',
    )
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)
    assert cli.main(["build", "--quiet"]) == 0
    ar_calls = [call for call in calls if call[0] == "fake-ar"]
    assert ar_calls
    assert ar_calls[0][1] == "rcs"
    assert Path(ar_calls[0][2]).is_file()


def make_runner_package(root: Path) -> Path:
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(SOURCE)
    (root / "tests").mkdir()
    (root / "tests" / "smoke.pll").write_text(SOURCE)
    (root / "benches").mkdir()
    (root / "benches" / "speed.pll").write_text(SOURCE)
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "pkg"\npath = "src/main.pll"\n'
        '[[test]]\nname = "smoke"\npath = "tests/smoke.pll"\n'
        '[[bench]]\nname = "speed"\npath = "benches/speed.pll"\n'
    )
    return root


@pytest.mark.parametrize(
    ("kind", "output", "profile"),
    [
        ("run", "pkg", "dev"),
        ("test", "tests/smoke", "dev"),
        ("bench", "benches/speed", "bench"),
    ],
)
def test_target_runner_invokes_binary(tmp_path, monkeypatch, kind, output, profile):
    root = make_runner_package(tmp_path / "pkg")
    write_config(
        root,
        '[build]\ntarget = "test-target"\n'
        '[target.test-target]\nrunner = "python3 runner.py --label"\n',
    )
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)
    argv = [kind, "--target", "test-target", "--", "arg"]
    assert cli.main(argv) == 0
    binary = root / "build" / profile / "test-target" / output
    runner_calls = [
        call for call in calls if call[:3] == ["python3", "runner.py", "--label"]
    ]
    assert len(runner_calls) == 1
    assert runner_calls[0][3:] == [str(binary), "arg"]


def test_json_message_format(tmp_path, monkeypatch, capsys):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)
    assert cli.main(["build", "--message-format", "json"]) == 0
    captured = capsys.readouterr()
    messages = [json.loads(line) for line in captured.out.splitlines() if line]
    reasons = [message["reason"] for message in messages]
    assert reasons[0] == "target-started"
    assert "target-finished" in reasons
    assert reasons[-1] == "build-finished"
    started = messages[0]
    assert started["target"]["name"] == "pkg"
    finished = next(
        message for message in messages if message["reason"] == "target-finished"
    )
    assert finished["success"] is True
    assert finished["package_id"].startswith("pkg 0.1.0")
    assert str(root / "build" / "dev" / "pkg") in finished["filenames"]
    assert finished["executable"] == str(root / "build" / "dev" / "pkg")
    assert messages[-1]["success"] is True
    assert messages[-1]["target_directory"] == str(root / "build")


def test_quiet_and_keep_going_are_accepted(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(root)
    calls = []
    fake_compiler(monkeypatch, calls)
    assert cli.main(["build", "--quiet", "--keep-going"]) == 0


def test_json_reports_failed_build(tmp_path, monkeypatch, capsys):
    root = make_package(tmp_path / "pkg")
    monkeypatch.chdir(root)

    def failing_compiler(command, cwd=None, env=None, **kwargs):
        if "--module-path" in command:
            return Result(returncode=1)
        return Result()

    monkeypatch.setattr(subprocess, "run", failing_compiler)
    assert cli.main(["build", "--message-format", "json"]) == 1
    captured = capsys.readouterr()
    messages = [json.loads(line) for line in captured.out.splitlines() if line]
    finished = next(
        message for message in messages if message["reason"] == "target-finished"
    )
    assert finished["success"] is False
    assert finished["status"] == "failed"
    assert messages[-1]["reason"] == "build-finished"
    assert messages[-1]["success"] is False


def test_config_env_reaches_compiler(tmp_path, monkeypatch):
    root = make_package(tmp_path / "pkg")
    write_config(
        root,
        '[env]\nCONFIG_VALUE = "configured"\n'
        'CONFIG_PATH = { value = "data", relative = true }\n',
    )
    monkeypatch.chdir(root)
    environments = []

    def run(command, cwd=None, env=None, **kwargs):
        command = [str(item) for item in command]
        if "--module-path" in command:
            environments.append(env)
            if "-o" in command:
                output = Path(command[command.index("-o") + 1])
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_text("output")
            if "--emit-header-dir" in command:
                directory = Path(command[command.index("--emit-header-dir") + 1])
                directory.mkdir(parents=True, exist_ok=True)
                (directory / "main.h").write_text("/* header */\n")
        return Result()

    monkeypatch.setattr(subprocess, "run", run)
    assert cli.main(["build", "--quiet"]) == 0
    assert environments
    assert environments[0]["CONFIG_VALUE"] == "configured"
    assert environments[0]["CONFIG_PATH"] == str(root / "data")
