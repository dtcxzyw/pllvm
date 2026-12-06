import json
import subprocess
from pathlib import Path

import pytest
import tomlkit

from pllvm_pkg import build, cli, dependencies


def _write_package(root: Path, name: str, extra: str = "") -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    (root / "pllvm.toml").write_text(
        f'[package]\nname = "{name}"\nversion = "0.1.0"\n' + extra
    )


def _write_library(root: Path, name: str) -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "src").mkdir(exist_ok=True)
    (root / "src" / "lib.pll").write_text(
        "define i32 @value() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "pllvm.toml").write_text(
        f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        f'[lib]\nname = "{name}"\npath = "src/lib.pll"\n'
    )


def test_target_condition_matching():
    linux = "x86_64-unknown-linux-gnu"
    assert cli.target_condition_matches("cfg(unix)", linux)
    assert cli.target_condition_matches('cfg(target_arch = "x86_64")', linux)
    assert cli.target_condition_matches('cfg(target_os = "linux")', linux)
    assert cli.target_condition_matches('cfg(target_family = "unix")', linux)
    assert cli.target_condition_matches('cfg(target_env = "gnu")', linux)
    assert cli.target_condition_matches('cfg(target_vendor = "unknown")', linux)
    assert cli.target_condition_matches('cfg(target_pointer_width = "64")', linux)
    assert cli.target_condition_matches("cfg(not(windows))", linux)
    assert cli.target_condition_matches(
        'cfg(all(unix, target_pointer_width = "64"))', linux
    )
    assert cli.target_condition_matches(
        'cfg(any(windows, target_arch = "x86_64"))', linux
    )
    assert not cli.target_condition_matches('cfg(target_arch = "aarch64")', linux)
    assert not cli.target_condition_matches("cfg(windows)", linux)
    assert cli.target_condition_matches("x86_64-unknown-linux-gnu", linux)
    assert not cli.target_condition_matches("aarch64-unknown-linux-gnu", linux)

    windows = "aarch64-pc-windows-msvc"
    assert cli.target_condition_matches("cfg(windows)", windows)
    assert cli.target_condition_matches('cfg(target_os = "windows")', windows)
    assert cli.target_condition_matches('cfg(target_arch = "aarch64")', windows)
    assert not cli.target_condition_matches("cfg(unix)", windows)


def test_target_condition_uses_host_when_target_is_omitted(monkeypatch):
    monkeypatch.setattr(dependencies, "host_target_triple", lambda: "x86_64-test-linux")
    assert cli.target_condition_matches("cfg(unix)")
    assert cli.target_condition_matches("x86_64-test-linux")
    assert not cli.target_condition_matches("cfg(windows)")


def test_malformed_cfg_expressions_are_rejected():
    for expression in (
        "cfg(bogus)",
        "cfg(all(unix)",
        "cfg()",
        "cfg(target_arch = aarch64)",
        'cfg(target_arch = "aarch64"',
        "cfg(unix) extra",
        'cfg(feature = "x")',
    ):
        with pytest.raises(SystemExit) as error:
            cli.parse_cfg_expression(expression)
        assert "cfg" in str(error.value)


def test_target_and_dev_dependency_selection(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../dev" }\n'
        "[target.'cfg(unix)'.dependencies]\n"
        'unix = { path = "../unix" }\n'
        "[target.'cfg(windows)'.dependencies]\n"
        'windows = { path = "../windows" }\n'
        "[target.'x86_64-unknown-linux-gnu'.dev-dependencies]\n"
        'exact = { path = "../exact" }\n'
    )
    document = cli.load_manifest(manifest)
    linux = "x86_64-unknown-linux-gnu"
    selected = cli.active_dependency_map(document, target=linux)
    assert list(selected) == ["normal", "unix"]
    selected = cli.active_dependency_map(document, target=linux, include_dev=True)
    assert list(selected) == ["normal", "dev", "unix", "exact"]
    selected = cli.active_dependency_map(document, target="x86_64-pc-windows-msvc")
    assert list(selected) == ["normal", "windows"]


def test_dev_and_normal_dependency_specs_unify(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nshared = { path = "../shared", features = ["one"] }\n'
        "[dev-dependencies]\n"
        'shared = { path = "../shared", features = ["two"], '
        "default-features = false }\n"
    )
    document = cli.load_manifest(manifest)
    spec = cli.active_dependency_map(
        document, target="x86_64-unknown-linux-gnu", include_dev=True
    )["shared"]
    assert spec["features"] == ["one", "two"]
    assert spec["default-features"] is True


def test_manifest_validates_dependency_conflicts_and_cfg(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nshared = { path = "../one" }\n'
        '[dev-dependencies]\nshared = { path = "../two" }\n'
    )
    document = cli.load_manifest(manifest)
    with pytest.raises(SystemExit) as error:
        cli.validate_manifest(document, tmp_path)
    assert "different sources" in str(error.value)

    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        "[target.'cfg(unix'.dependencies]\n"
        'dep = { path = "../dep" }\n'
    )
    document = cli.load_manifest(manifest)
    with pytest.raises(SystemExit) as error:
        cli.validate_manifest(document, tmp_path)
    assert "malformed cfg" in str(error.value)


def test_workspace_dependency_and_package_inheritance(tmp_path):
    workspace = tmp_path / "ws"
    dep = workspace / "crates" / "dep"
    app = workspace / "crates" / "app"
    _write_package(dep, "dep")
    _write_package(app, "app")
    (workspace / "pllvm.toml").write_text(
        '[workspace]\nmembers = ["crates/*"]\n'
        "[workspace.package]\n"
        'version = "1.2.3"\nauthors = ["A"]\nlicense = "MIT"\ndialect = 3\n'
        "[workspace.dependencies]\n"
        'dep = { path = "crates/dep", features = ["base"] }\n'
    )
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\n'
        "version.workspace = true\n"
        "authors.workspace = true\n"
        "license = { workspace = true }\n"
        "dialect.workspace = true\n"
        "[dependencies]\n"
        'dep = { workspace = true, features = ["extra"], optional = true, '
        "default-features = false }\n"
        "[dev-dependencies]\n"
        'dev = { workspace = true, features = ["dev-only"] }\n'
    )
    (workspace / "pllvm.toml").write_text(
        (workspace / "pllvm.toml").read_text()
        + "[workspace.dependencies.dev]\n"
        + 'path = "crates/dep"\n'
    )
    document = cli.load_manifest(app / "pllvm.toml")
    package = document["package"]
    assert package["version"] == "1.2.3"
    assert package["authors"] == ["A"]
    assert package["license"] == "MIT"
    assert package["dialect"] == 3
    spec = document["dependencies"]["dep"]
    assert spec["path"] == str(dep.resolve())
    assert spec["features"] == ["base", "extra"]
    assert spec["optional"] is True
    assert spec["default-features"] is False
    assert document["dev-dependencies"]["dev"]["features"] == ["dev-only"]


def test_workspace_dependency_rejects_source_overrides_and_missing_fields(tmp_path):
    workspace = tmp_path / "ws"
    app = workspace / "app"
    _write_package(app, "app")
    (workspace / "pllvm.toml").write_text(
        '[workspace]\nmembers = ["app"]\n'
        "[workspace.package]\n"
        'version = "1.0.0"\n'
        "[workspace.dependencies]\n"
        'dep = { path = "dep" }\n'
    )
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion.workspace = true\n'
        "[dependencies]\n"
        'dep = { workspace = true, path = "../other" }\n'
    )
    with pytest.raises(SystemExit) as error:
        cli.load_manifest(app / "pllvm.toml")
    assert "cannot override 'path'" in str(error.value)

    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion.workspace = true\n'
        "[dependencies]\nmissing = { workspace = true }\n"
    )
    with pytest.raises(SystemExit) as error:
        cli.load_manifest(app / "pllvm.toml")
    assert "no entry" in str(error.value)

    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nreadme.workspace = true\n'
    )
    with pytest.raises(SystemExit) as error:
        cli.load_manifest(app / "pllvm.toml")
    assert "does not define 'readme'" in str(error.value)


def test_add_and_remove_preserve_workspace_inheritance(tmp_path, monkeypatch):
    workspace = tmp_path / "ws"
    app = workspace / "app"
    _write_package(app, "app")
    (workspace / "pllvm.toml").write_text(
        '[workspace]\nmembers = ["app"]\n'
        "[workspace.package]\n"
        'version = "1.0.0"\n'
        "[workspace.dependencies]\n"
        'dep = { path = "dep" }\n'
    )
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion.workspace = true\n'
        "[dependencies]\ndep = { workspace = true }\n"
    )
    monkeypatch.chdir(app)
    assert (
        cli.main(
            [
                "add",
                "extra",
                "--git",
                "https://example/extra",
                "--tag",
                "v1",
                "--dev",
            ]
        )
        == 0
    )
    text = (app / "pllvm.toml").read_text()
    assert "version.workspace = true" in text
    assert "workspace = true" in text
    assert "extra" in text
    assert cli.main(["remove", "extra", "--dev"]) == 0
    text = (app / "pllvm.toml").read_text()
    assert "version.workspace = true" in text
    assert "workspace = true" in text
    assert "extra" not in text


def test_lockfile_includes_all_dependency_tables(tmp_path):
    app = tmp_path / "app"
    _write_package(app, "app")
    for name in ("normal", "dev", "build", "target"):
        _write_package(tmp_path / name, name)
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../dev" }\n'
        '[build-dependencies]\nbuild = { path = "../build" }\n'
        "[target.'cfg(unix)'.dependencies]\n"
        'target = { path = "../target" }\n'
    )
    document = cli.load_manifest(app / "pllvm.toml")
    cli.write_lockfile(app, document, offline=True)
    lock = tomlkit.parse((app / "pllvm.lock").read_text())
    names = {str(entry["name"]) for entry in lock["package"]}
    assert names == {"normal", "dev", "build", "target"}


def test_workspace_lockfile_includes_dev_and_target_dependencies(tmp_path):
    workspace = tmp_path / "ws"
    app = workspace / "app"
    _write_package(app, "app")
    for name in ("normal", "dev", "build", "target"):
        _write_package(tmp_path / name, name)
    (workspace / "pllvm.toml").write_text('[workspace]\nmembers = ["app"]\n')
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../../../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../../../dev" }\n'
        '[build-dependencies]\nbuild = { path = "../../../build" }\n'
        "[target.'cfg(windows)'.dependencies]\n"
        'target = { path = "../../../target" }\n'
    )
    document = cli.load_manifest(app / "pllvm.toml")
    cli.write_lockfile(app, document, offline=True)
    lock = tomlkit.parse((workspace / "pllvm.lock").read_text())
    names = {str(entry["name"]) for entry in lock["package"]}
    assert names == {"normal", "dev", "build", "target"}
    cli.ensure_lock(app, document, offline=True)


def test_feature_resolution_includes_dev_dependencies_only_when_requested(
    tmp_path,
):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../dev", optional = true }\n'
        '[features]\ndefault = []\ndev-on = ["dep:dev", "normal/fancy"]\n'
    )
    document = cli.load_manifest(manifest)
    normal = cli.resolve_features(document, [])
    assert "dev" not in normal.enabled_dependencies
    assert "normal" in normal.enabled_dependencies
    without_dev = cli.resolve_features(document, ["dev-on"])
    assert "dev" not in without_dev.enabled_dependencies
    assert without_dev.dep_features["normal"] == {"fancy"}
    testing = cli.resolve_features(document, ["dev-on"], include_dev=True)
    assert "dev" in testing.enabled_dependencies
    assert testing.dep_features["normal"] == {"fancy"}


def _fake_compiler(calls):
    def fake_run(command, cwd=None, env=None, **kwargs):
        calls.append(list(command))
        if "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "out.h").write_text("/* header */")
        if "--emit-interface" in command:
            interface = Path(command[command.index("--emit-interface") + 1])
            interface.parent.mkdir(parents=True, exist_ok=True)
            interface.write_text("interface")

        class Result:
            returncode = 0
            stdout = ""
            stderr = ""

        return Result()

    return fake_run


def test_dev_dependencies_are_linked_only_for_test_targets(tmp_path, monkeypatch):
    app = tmp_path / "app"
    (app / "src").mkdir(parents=True)
    (app / "tests").mkdir()
    (app / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (app / "tests" / "smoke.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    _write_library(tmp_path / "devdep", "devdep")
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "app"\npath = "src/main.pll"\n'
        '[dev-dependencies]\ndevdep = { path = "../devdep" }\n'
    )
    calls = []
    monkeypatch.setattr(subprocess, "run", _fake_compiler(calls))
    monkeypatch.setenv("PLLVM_ARTIFACT_CACHE", str(tmp_path / "cache"))
    monkeypatch.chdir(app)

    assert cli.main(["build", "--quiet"]) == 0
    normal = [call for call in calls if call and call[0] == "pllvm"]
    assert normal
    assert all("devdep=" not in argument for call in normal for argument in call)
    assert all(not any("devdep" in argument for argument in call) for call in normal)

    calls.clear()
    assert cli.main(["test", "--no-run", "--quiet"]) == 0
    test_call = next(
        call for call in calls if call and call[0] == "pllvm" and "app.smoke" in call
    )
    assert any("devdep=" in argument for argument in test_call)
    assert any(argument.endswith("/devdep/build/dev/devdep") for argument in test_call)


def test_target_specific_dependencies_are_linked_for_matching_targets(
    tmp_path, monkeypatch
):
    app = tmp_path / "app"
    (app / "src").mkdir(parents=True)
    (app / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    for name in ("normal", "arm", "other"):
        _write_library(tmp_path / name, name)
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "app"\npath = "src/main.pll"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        "[target.'cfg(target_arch = \"aarch64\")'.dependencies]\n"
        'arm = { path = "../arm" }\n'
        "[target.'test-other-triple'.dependencies]\n"
        'other = { path = "../other" }\n'
    )
    monkeypatch.setattr(
        dependencies, "host_target_triple", lambda: "x86_64-unknown-linux-gnu"
    )
    monkeypatch.setattr(build, "host_target_triple", lambda: "x86_64-unknown-linux-gnu")
    calls = []
    monkeypatch.setattr(subprocess, "run", _fake_compiler(calls))
    monkeypatch.setenv("PLLVM_ARTIFACT_CACHE", str(tmp_path / "cache"))
    monkeypatch.chdir(app)

    def build_command(*arguments):
        calls.clear()
        assert cli.main(["build", "--quiet", *arguments]) == 0
        return next(
            call for call in calls if call and call[0] == "pllvm" and "app.main" in call
        )

    host = build_command()
    assert any("normal=" in argument for argument in host)
    assert all("arm=" not in argument for argument in host)
    assert all("other=" not in argument for argument in host)

    arm = build_command("--target", "aarch64-unknown-linux-gnu")
    assert any("normal=" in argument for argument in arm)
    assert any("arm=" in argument for argument in arm)
    assert all("other=" not in argument for argument in arm)

    other = build_command("--target", "test-other-triple")
    assert any("other=" in argument for argument in other)
    assert all("arm=" not in argument for argument in other)


def test_metadata_reports_dependency_kinds_and_targets(tmp_path, monkeypatch, capsys):
    app = tmp_path / "app"
    _write_package(app, "app")
    for name in ("normal", "dev", "build", "target"):
        _write_package(tmp_path / name, name)
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../dev" }\n'
        '[build-dependencies]\nbuild = { path = "../build" }\n'
        "[target.'cfg(unix)'.dependencies]\n"
        'target = { path = "../target" }\n'
    )
    monkeypatch.chdir(app)
    assert cli.main(["metadata"]) == 0
    output = capsys.readouterr().out
    metadata = json.loads(output[output.index("{") :])
    package = next(
        package for package in metadata["packages"] if package["name"] == "app"
    )
    entries = {entry["name"]: entry for entry in package["dependencies"]}
    assert entries["normal"]["kind"] is None
    assert entries["normal"]["kind_name"] == "normal"
    assert entries["normal"]["target"] is None
    assert entries["dev"]["kind"] == "dev"
    assert entries["build"]["kind"] == "build"
    assert entries["target"]["target"] == "cfg(unix)"
    app_id = package["id"]
    node = next(node for node in metadata["resolve"]["nodes"] if node["id"] == app_id)
    kinds = {
        (entry["kind"], entry["target"])
        for dependency in node["deps"]
        for entry in dependency["dep_kinds"]
    }
    assert (None, None) in kinds
    assert ("dev", None) in kinds
    assert ("build", None) in kinds
    assert (None, "cfg(unix)") in kinds


def test_tree_reports_dependency_kinds_and_targets(tmp_path, monkeypatch, capsys):
    app = tmp_path / "app"
    _write_package(app, "app")
    for name in ("normal", "dev", "target"):
        _write_package(tmp_path / name, name)
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nnormal = { path = "../normal" }\n'
        '[dev-dependencies]\ndev = { path = "../dev" }\n'
        "[target.'cfg(unix)'.build-dependencies]\n"
        'target = { path = "../target" }\n'
    )
    monkeypatch.chdir(app)
    assert cli.main(["tree"]) == 0
    output = capsys.readouterr().out
    assert "normal" in output
    assert "dev" in output
    assert "build" in output
    assert "cfg(unix)" in output


def test_add_and_remove_dependency_kinds_and_targets(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin", "--vcs", "none"]) == 0
    app = tmp_path / "app"
    monkeypatch.chdir(app)
    assert (
        cli.main(
            [
                "add",
                "devdep",
                "--git",
                "https://example/dev",
                "--tag",
                "v1",
                "--dev",
                "--target",
                "cfg(unix)",
            ]
        )
        == 0
    )
    document = cli.load_manifest(app / "pllvm.toml")
    target = document["target"]["cfg(unix)"]
    assert "devdep" in target["dev-dependencies"]
    assert cli.main(["remove", "devdep", "--target", "cfg(unix)"]) == 0
    document = cli.load_manifest(app / "pllvm.toml")
    assert "target" not in document or "cfg(unix)" not in document.get("target", {})

    assert (
        cli.main(
            [
                "add",
                "builddep",
                "--git",
                "https://example/build",
                "--tag",
                "v1",
                "--build",
            ]
        )
        == 0
    )
    assert (
        cli.main(
            [
                "add",
                "shared",
                "--git",
                "https://example/shared",
                "--tag",
                "v1",
                "--dev",
            ]
        )
        == 0
    )
    assert (
        cli.main(
            [
                "add",
                "shared",
                "--git",
                "https://example/shared",
                "--tag",
                "v1",
                "--dev",
                "--target",
                "cfg(windows)",
            ]
        )
        == 0
    )
    with pytest.raises(SystemExit) as error:
        cli.main(["remove", "shared"])
    assert "ambiguous" in str(error.value)
    with pytest.raises(SystemExit) as error:
        cli.main(["remove", "shared", "--dev"])
    assert "ambiguous" in str(error.value)
    assert cli.main(["remove", "shared", "--dev", "--target", "cfg(windows)"]) == 0
    document = cli.load_manifest(app / "pllvm.toml")
    assert "shared" in document["dev-dependencies"]
    assert "cfg(windows)" not in document.get("target", {})
    assert cli.main(["remove", "shared", "--dev"]) == 0
    document = cli.load_manifest(app / "pllvm.toml")
    assert "shared" not in document.get("dev-dependencies", {})
    with pytest.raises(SystemExit) as error:
        cli.main(["remove", "missing"])
    assert "not found" in str(error.value)
