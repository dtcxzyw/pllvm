import json
import subprocess
from pathlib import Path

from pllvm_pkg import build, cli, dependencies


def test_new_binary_package(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    assert (root / "pllvm.toml").exists()
    assert (root / "src" / "main.pll").exists()
    manifest = (root / "pllvm.toml").read_text()
    assert 'name = "hello"' in manifest
    assert "[[bin]]" in manifest


def test_new_initializes_git_by_default(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    assert (root / ".git").is_dir()
    assert (root / ".gitignore").read_text() == "/build/\n"


def test_new_vcs_none_skips_git(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin", "--vcs", "none"]) == 0
    root = tmp_path / "hello"
    assert not (root / ".git").exists()
    assert not (root / ".gitignore").exists()


def test_new_does_not_nest_git_repository(tmp_path, monkeypatch):
    (tmp_path / ".git").mkdir()
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    assert not (root / ".git").exists()
    assert not (root / ".gitignore").exists()


def test_new_in_workspace_initializes_workspace_repository(tmp_path, monkeypatch):
    workspace = tmp_path / "ws"
    workspace.mkdir()
    (workspace / "pllvm.toml").write_text("[workspace]\nmembers = []\n")
    monkeypatch.chdir(workspace)
    assert cli.main(["new", "crates/a", "--bin"]) == 0
    assert (workspace / ".git").is_dir()
    assert (workspace / ".gitignore").read_text() == "/build/\n"
    assert not (workspace / "crates" / "a" / ".git").exists()
    assert "crates/a" in (workspace / "pllvm.toml").read_text()


def test_add_remove_and_tree(tmp_path, monkeypatch, capsys):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    monkeypatch.chdir(root)
    manifest_path = root / "pllvm.toml"
    manifest_path.write_text(
        manifest_path.read_text() + '\n[dependencies]\nutil = { path = "../util" }\n'
    )
    manifest = manifest_path.read_text()
    assert "dependencies" in manifest
    assert "util" in manifest and "../util" in manifest
    assert cli.main(["tree"]) == 0
    captured = capsys.readouterr()
    assert "hello" in captured.out
    assert "util" in captured.out
    assert cli.main(["remove", "util"]) == 0
    assert "util" not in (root / "pllvm.toml").read_text()


def test_manifest_edit_preserves_comments(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "commented", "--bin"]) == 0
    root = tmp_path / "commented"
    manifest = root / "pllvm.toml"
    manifest.write_text("# package identity\n" + manifest.read_text())
    monkeypatch.chdir(root)
    manifest.write_text(
        manifest.read_text() + '\n[dependencies]\ndep = { path = "../dep" }\n'
    )
    assert cli.main(["remove", "dep"]) == 0
    text = manifest.read_text()
    assert text.startswith("# package identity")
    assert 'dep = { path = "../dep" }' not in text


def test_git_dependency_is_pinned(tmp_path, monkeypatch):
    import subprocess

    repo = tmp_path / "dep"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    (repo / "README").write_text("dep\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "init"], cwd=repo, check=True, capture_output=True
    )
    subprocess.run(["git", "tag", "v1"], cwd=repo, check=True)

    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    app = tmp_path / "app"
    monkeypatch.chdir(app)
    assert cli.main(["add", "dep", "--git", str(repo), "--tag", "v1"]) == 0
    assert cli.main(["fetch"]) == 0
    lock = (app / "pllvm.lock").read_text()
    assert "commit =" in lock
    assert (app / "vendor" / "dep" / ".git").is_dir()


def test_manifest_validation_rejects_duplicate_targets(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "dup"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "same"\npath = "src/a.pll"\n'
        '[[bin]]\nname = "same"\npath = "src/b.pll"\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.validate_manifest(document, tmp_path)
    except SystemExit as error:
        assert "duplicate target name" in str(error)
    else:
        raise AssertionError("duplicate targets were accepted")


def test_manifest_validation_rejects_conflicting_dependency(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "bad"\nversion = "0.1.0"\n'
        '[dependencies]\nfoo = { git = "https://x", rev = "a", tag = "b" }\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.validate_manifest(document, tmp_path)
    except SystemExit as error:
        assert "multiple references" in str(error)
    else:
        raise AssertionError("conflicting dependency was accepted")


def test_dependency_flags_support_renames_and_patches(tmp_path):
    (tmp_path / "foo").mkdir()
    (tmp_path / "foo" / "pllvm.toml").write_text(
        '[package]\nname = "actual"\nversion = "0.1.0"\n'
    )
    (tmp_path / "patched").mkdir()
    (tmp_path / "patched" / "pllvm.toml").write_text(
        '[package]\nname = "fixed"\nversion = "0.1.0"\n'
    )
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        "[dependencies]\n"
        'renamed = { path = "foo", package = "actual" }\n'
        'fixed = "1"\n'
        '[patch]\nfixed = { path = "patched" }\n'
    )
    document = cli.load_manifest(manifest)
    flags = cli.dependency_flags(document, tmp_path, "dev")
    assert "--package" in flags
    assert f"actual={tmp_path / 'foo'}" in flags
    assert f"fixed={tmp_path / 'patched'}" in flags


def test_dev_profile_enables_debug_info():
    import tomlkit

    document = tomlkit.parse('[package]\nname = "app"\nversion = "0.1.0"\n')
    profile = cli.resolve_profile(document, "dev")
    assert profile["debug"] is True
    assert profile["debug-assertions"] is True


def test_profile_resolution_inherits_and_overrides():
    import tomlkit

    document = tomlkit.parse(
        '[profile.fast]\ninherits = "release"\nopt-level = 3\n'
        '[profile.fast.cfg]\nfeature = "on"\n'
    )
    profile = cli.resolve_profile(document, "fast")
    assert profile["opt-level"] == 3
    assert profile["cfg"]["feature"] == "on"
    assert cli.resolve_profile(document, "release")["opt-level"] == 2


def test_git_dependency_monorepo_path(tmp_path):
    import subprocess

    repo = tmp_path / "mono"
    package = repo / "pkgs" / "util"
    package.mkdir(parents=True)
    (package / "pllvm.toml").write_text('[package]\nname = "util"\nversion = "0.1.0"\n')
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "init"], cwd=repo, check=True, capture_output=True
    )

    root = tmp_path / "app"
    root.mkdir()
    resolved = cli.ensure_git_dependency(
        "util", {"git": str(repo), "path": "pkgs/util"}, root, False
    )
    assert resolved == root / "vendor" / "util" / "pkgs" / "util"
    assert (resolved / "pllvm.toml").exists()


def test_git_revision_resolves_tags_and_branches(tmp_path):
    import subprocess

    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    (repo / "README").write_text("one\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "one"], cwd=repo, check=True, capture_output=True
    )
    commit = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=repo,
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    subprocess.run(["git", "tag", "v1"], cwd=repo, check=True)
    subprocess.run(["git", "branch", "stable"], cwd=repo, check=True)

    assert cli.git_revision(str(repo), "v1") == commit
    assert cli.git_revision(str(repo), "stable") == commit


def test_manifest_rejects_version_dependency_without_patch(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "bad"\nversion = "0.1.0"\n[dependencies]\nfoo = "1.0"\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.validate_manifest(document, tmp_path)
    except SystemExit as error:
        assert "no registry" in str(error)
    else:
        raise AssertionError("version dependency was accepted")


def test_manifest_accepts_dev_and_target_dependencies(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dev-dependencies]\ndev = { path = "../dev" }\n'
        "[target.'cfg(unix)'.dependencies]\n"
        'unix = { path = "../unix" }\n'
        "[target.'cfg(windows)'.dev-dependencies]\n"
        'win = { path = "../win" }\n'
        "[target.'cfg(any(unix, windows))'.build-dependencies]\n"
        'tool = { path = "../tool" }\n'
    )
    document = cli.load_manifest(manifest)
    cli.validate_manifest(document, tmp_path)
    assert [entry.name for entry in cli.iter_dependency_declarations(document)] == [
        "dev",
        "unix",
        "win",
        "tool",
    ]


def test_manifest_accepts_version_dependency_with_patch(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nfixed = "1"\n'
        '[patch]\nfixed = { path = "../fixed" }\n'
    )
    document = cli.load_manifest(manifest)
    cli.validate_manifest(document, tmp_path)


def test_manifest_accepts_documented_fields(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "fields"\nversion = "0.1.0"\n'
        '[c]\nsystem-include-dirs = ["/usr/include"]\n'
        'standard = "c11"\n'
        "[codegen]\ndefault-nounwind = true\ndefault-noundef = true\n"
        'default-fast-math = ["nnan", "ninf"]\n'
        '[build]\nscript = "tools/build.py"\n'
        'deployment-target = "13.0"\nrpath = ["@loader_path/../lib"]\n'
        '[profile.fast]\ninherits = "release"\n'
        'debug = "line-tables"\nsplit-debuginfo = "packed"\n'
        'debug-info-format = "dwarf"\n'
    )
    document = cli.load_manifest(manifest)
    cli.validate_manifest(document, tmp_path)


def test_manifest_rejects_empty_and_conflicting_tables(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "bad"\nversion = "0.1.0"\n[dependencies]\nfoo = {}\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.validate_manifest(document, tmp_path)
    except SystemExit as error:
        assert "empty" in str(error)
    else:
        raise AssertionError("empty dependency was accepted")

    manifest.write_text(
        '[package]\nname = "bad"\nversion = "0.1.0"\n'
        '[dependencies]\nfoo = { path = "../foo", rev = "a" }\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.validate_manifest(document, tmp_path)
    except SystemExit as error:
        assert "path dependency" in str(error)
    else:
        raise AssertionError("path dependency with revision was accepted")


def test_add_git_tag_branch_and_update_selection(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    monkeypatch.chdir(root)
    assert cli.main(["add", "tagged", "--git", "https://example/x", "--tag", "v1"]) == 0
    assert 'tag = "v1"' in (root / "pllvm.toml").read_text()

    calls = []
    monkeypatch.setattr(
        dependencies,
        "git_revision",
        lambda url, reference: calls.append(reference) or "a" * 40,
    )
    assert cli.main(["update", "tagged"]) == 0
    assert calls[-1] == "v1"


def test_dependency_flags_include_transitive_packages(tmp_path):
    app = tmp_path / "app"
    middle = tmp_path / "middle"
    leaf = tmp_path / "leaf"
    for root, _ in ((app, "app"), (middle, "middle"), (leaf, "leaf")):
        root.mkdir()
        (root / "src").mkdir()
    (middle / "pllvm.toml").write_text(
        '[package]\nname = "middle"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    (leaf / "pllvm.toml").write_text('[package]\nname = "leaf"\nversion = "0.1.0"\n')
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nmiddle = { path = "../middle" }\n'
    )
    document = cli.load_manifest(manifest)
    flags = cli.dependency_flags(document, app, "dev")
    assert f"middle={middle}" in flags
    assert f"leaf={leaf}" in flags


def test_output_directory_is_target_qualified(tmp_path):
    dev = cli.package_output_dir(tmp_path, "dev", None)
    cross = cli.package_output_dir(tmp_path, "dev", "aarch64-unknown-linux-gnu")
    assert dev == tmp_path / "build" / "dev"
    assert cross != dev
    assert cross.parent == dev


def test_lockfile_validation_rejects_stale_manifest(tmp_path):
    root = tmp_path / "app"
    root.mkdir()
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\ndep = { path = "../dep" }\n'
    )
    document = cli.load_manifest(manifest)
    cli.write_lockfile(root, document, offline=True)
    cli.ensure_lock(root, document, offline=True)

    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\ndep = { path = "../other" }\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.ensure_lock(root, document, offline=True)
    except SystemExit as error:
        assert "no longer matches" in str(error)
    else:
        raise AssertionError("stale lockfile was accepted")


def test_dependency_name_mismatch_is_rejected(tmp_path):
    dep = tmp_path / "dep"
    dep.mkdir()
    (dep / "pllvm.toml").write_text('[package]\nname = "real"\nversion = "0.1.0"\n')
    app = tmp_path / "app"
    app.mkdir()
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nalias = { path = "../dep" }\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.dependency_flags(document, app, "dev")
    except SystemExit as error:
        assert "manifest expects 'alias'" in str(error)
    else:
        raise AssertionError("dependency name mismatch was accepted")


def test_test_passthrough_arguments_reach_the_binary(monkeypatch):
    captured = {}

    def fake_test(args):
        captured["filter"] = args.filter
        captured["args"] = args.args
        return 0

    monkeypatch.setattr(cli, "command_test", fake_test)
    assert cli.main(["test", "smoke", "--", "--list"]) == 0
    assert captured == {"filter": "smoke", "args": ["--list"]}

    assert cli.main(["test", "--", "--list"]) == 0
    assert captured == {"filter": None, "args": ["--list"]}


def test_passthrough_is_rejected_for_build(monkeypatch):
    monkeypatch.setattr(cli, "command_build", lambda args: 0)
    try:
        cli.main(["build", "--", "arg"])
    except SystemExit as error:
        assert error.code == 2
    else:
        raise AssertionError("build accepted arguments after --")


def test_ubi_parser_and_passthrough():
    args = cli.build_parser().parse_args(["ubi", "--bin", "hello"])
    assert args.command == "ubi"
    assert args.bin == "hello"
    head, passthrough = cli._split_passthrough(
        ["ubi", "--bin", "hello", "--", "alpha", "beta"]
    )
    assert head == ["ubi", "--bin", "hello"]
    assert passthrough == ["alpha", "beta"]


def test_package_ubi_preserves_guest_dashdash(tmp_path, monkeypatch):
    from pllvm_pkg import commands

    root = tmp_path / "app"
    (root / "src").mkdir(parents=True)
    (root / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "hello"\npath = "src/main.pll"\n'
    )
    (root / "src" / "main.pll").write_text("define i32 @main() { ret i32 0 }\n")
    ir = root / "build" / "dev" / "cache" / "prebuilt" / "hello.ll"
    ir.parent.mkdir(parents=True)
    ir.write_text("; dummy IR\n")

    monkeypatch.setattr(commands, "command_build", lambda args: 0)
    monkeypatch.setattr(commands, "compiler", lambda: "pllvm")
    captured = {}

    def fake_run(command, **kwargs):
        captured["command"] = command
        return subprocess.CompletedProcess(command, 0)

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    assert cli.main(["ubi", "--bin", "hello", "--", "--", "--flag"]) == 0
    command_line = captured["command"]
    separator = command_line.index("--")
    assert command_line[separator + 1 :] == ["--", "--flag"]


def test_build_parser_accepts_remark_options():
    args = cli.build_parser().parse_args(
        cli._normalize_remark_arguments(
            [
                "build",
                "-Rpass=inline",
                "-Rpass-missed=loop",
                "-Rinline",
                "-fsave-optimization-record=bitstream",
                "-foptimization-record-file=remarks.yaml",
                "-foptimization-record-passes=loop",
                "-fdiagnostics-show-hotness",
                "-fno-diagnostics-show-hotness",
                "-fno-save-optimization-record",
            ]
        )
    )
    assert args.remark_options == [
        "-Rpass=inline",
        "-Rpass-missed=loop",
        "-Rinline",
        "-fsave-optimization-record=bitstream",
        "-foptimization-record-file=remarks.yaml",
        "-foptimization-record-passes=loop",
        "-fdiagnostics-show-hotness",
        "-fno-diagnostics-show-hotness",
        "-fno-save-optimization-record",
    ]


def test_build_forwards_remark_options(tmp_path, monkeypatch):
    from pathlib import Path

    root = tmp_path / "demo"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "pllvm.toml").write_text(
        '[package]\nname = "demo"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "demo"\npath = "src/main.pll"\n'
    )
    calls = []

    def fake_run(command, cwd=None, env=None, **kwargs):
        calls.append(list(command))
        if "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "demo.h").write_text("/* header */")

        class Result:
            returncode = 0
            stdout = ""

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    remarks = [
        "-Rpass=inline",
        "-Rpass-missed=loop",
        "-Rinline",
        "-fsave-optimization-record=bitstream",
        "-foptimization-record-file=remarks.yaml",
        "-foptimization-record-passes=loop",
        "-fdiagnostics-show-hotness",
    ]
    assert cli.main(["build", *remarks]) == 0
    compiler_calls = [call for call in calls if call and call[0] == "pllvm"]
    assert compiler_calls
    command = compiler_calls[0]
    start = command.index("-Rpass=inline")
    assert command[start : start + len(remarks)] == remarks


def test_build_forwards_macos_link_options(tmp_path, monkeypatch):
    root = tmp_path / "demo"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "pllvm.toml").write_text(
        '[package]\nname = "demo"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "demo"\npath = "src/main.pll"\n'
        '[build]\ndeployment-target = "13.0"\n'
        'rpath = ["@loader_path/../lib"]\n'
    )
    calls = []

    def fake_run(command, cwd=None, env=None, **kwargs):
        calls.append(list(command))
        if "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "demo.h").write_text("/* header */")

        class Result:
            returncode = 0
            stdout = ""

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    assert cli.main(["build"]) == 0
    command = next(call for call in calls if call and call[0] == "pllvm")
    assert "--deployment-target" in command
    assert command[command.index("--deployment-target") + 1] == "13.0"
    assert "--rpath" in command
    assert command[command.index("--rpath") + 1] == "@loader_path/../lib"


def test_build_context_compile_and_link(tmp_path, monkeypatch):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "mod.pll").write_text("define i32 @f() {\nentry:\n  ret i32 0\n}\n")
    calls = []

    def fake_run(command, cwd=None, env=None):
        calls.append((list(command), cwd, env))

        class Result:
            returncode = 0

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    context = cli.BuildContext(
        root, "pkg", "dev", None, root / "build", ["profile=dev"], {}, []
    )
    output = context.compile("src/mod.pll")
    assert output == root / "build" / "mod.o"
    command = calls[-1][0]
    assert "--module-path" in command
    assert "pkg.mod" in command
    assert str(output) in context.extra_objects
    context.link("app", objects=[output])
    link_command = calls[-1][0]
    assert link_command[0] == "clang"
    assert str(output) in link_command
    assert context.run(["true"], cwd=".", check=True) == 0


def test_tree_prints_transitive_dependencies(tmp_path, monkeypatch, capsys):
    app = tmp_path / "app"
    middle = tmp_path / "middle"
    leaf = tmp_path / "leaf"
    for root, _ in ((app, "app"), (middle, "middle"), (leaf, "leaf")):
        root.mkdir()
    (middle / "pllvm.toml").write_text(
        '[package]\nname = "middle"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    (leaf / "pllvm.toml").write_text('[package]\nname = "leaf"\nversion = "0.1.0"\n')
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nmiddle = { path = "../middle" }\n'
    )
    monkeypatch.chdir(app)
    assert cli.main(["tree"]) == 0
    output = capsys.readouterr().out
    assert "app" in output
    assert "middle" in output
    assert "leaf" in output


def test_git_cache_supports_offline_vendoring(tmp_path, monkeypatch):
    import subprocess

    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    (repo / "pllvm.toml").write_text('[package]\nname = "cached"\nversion = "0.1.0"\n')
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "init"], cwd=repo, check=True, capture_output=True
    )
    cache = tmp_path / "cache"
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(cache))
    root = tmp_path / "app"
    root.mkdir()
    spec = {"git": str(repo)}
    resolved = cli.ensure_git_dependency("cached", spec, root, False)
    assert resolved.exists()
    assert any(cache.iterdir())
    import shutil

    shutil.rmtree(root / "vendor")
    resolved = cli.ensure_git_dependency("cached", spec, root, True)
    assert resolved.exists()


def test_lockfile_records_transitive_dependencies(tmp_path):
    import tomlkit

    leaf = tmp_path / "leaf"
    middle = tmp_path / "middle"
    app = tmp_path / "app"
    for root, _ in ((leaf, "leaf"), (middle, "middle"), (app, "app")):
        root.mkdir()
    (leaf / "pllvm.toml").write_text('[package]\nname = "leaf"\nversion = "0.1.0"\n')
    (middle / "pllvm.toml").write_text(
        '[package]\nname = "middle"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nmiddle = { path = "../middle" }\n'
    )
    cli.write_lockfile(app, cli.load_manifest(manifest), offline=True)
    lock = tomlkit.parse((app / "pllvm.lock").read_text())
    entries = {str(entry["name"]): entry for entry in lock["package"]}
    assert entries["middle"]["dependencies"] == ["leaf"]
    assert entries["leaf"]["source"] == "path"


def test_diamond_dependencies_are_deduplicated(tmp_path):
    leaf = tmp_path / "leaf"
    first = tmp_path / "first"
    second = tmp_path / "second"
    app = tmp_path / "app"
    for root, name in (
        (leaf, "leaf"),
        (first, "first"),
        (second, "second"),
        (app, "app"),
    ):
        root.mkdir()
        (root / "src").mkdir()
        (root / "pllvm.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        )
    (first / "pllvm.toml").write_text(
        '[package]\nname = "first"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    (second / "pllvm.toml").write_text(
        '[package]\nname = "second"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        "[dependencies]\n"
        'first = { path = "../first" }\n'
        'second = { path = "../second" }\n'
    )
    flags = cli.dependency_flags(cli.load_manifest(manifest), app, "dev")
    assert flags.count(f"leaf={leaf}") == 1


def test_git_revision_peels_annotated_tags(tmp_path):
    import subprocess

    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    (repo / "README").write_text("tag\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "tag"], cwd=repo, check=True, capture_output=True
    )
    commit = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=repo,
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    subprocess.run(["git", "tag", "-a", "v1", "-m", "release"], cwd=repo, check=True)
    assert cli.git_revision(str(repo), "v1") == commit


def test_vendored_path_dependency_fallback(tmp_path):
    app = tmp_path / "app"
    dep = tmp_path / "dep"
    app.mkdir()
    dep.mkdir()
    (dep / "pllvm.toml").write_text('[package]\nname = "dep"\nversion = "0.1.0"\n')
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\ndep = { path = "../missing" }\n'
    )
    import shutil

    (app / "vendor").mkdir()
    shutil.copytree(dep, app / "vendor" / "dep")
    document = cli.load_manifest(manifest)
    flags = cli.dependency_flags(document, app, "dev")
    assert f"dep={app / 'vendor' / 'dep'}" in flags


def test_update_refreshes_git_lock_and_fetch_checks_out(tmp_path, monkeypatch):
    import subprocess

    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(
        ["git", "config", "user.email", "test@example.com"], cwd=repo, check=True
    )
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    (repo / "README").write_text("one\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "one"], cwd=repo, check=True, capture_output=True
    )
    first = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=repo,
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    app = tmp_path / "app"
    app.mkdir()
    (app / "pllvm.toml").write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        f'[dependencies]\ndep = {{ git = "{repo}", branch = "master" }}\n'
    )
    monkeypatch.chdir(app)
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(tmp_path / "cache"))
    assert cli.main(["fetch"]) == 0
    lock = (app / "pllvm.lock").read_text()
    assert first in lock
    (repo / "README").write_text("two\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(
        ["git", "commit", "-m", "two"], cwd=repo, check=True, capture_output=True
    )
    second = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=repo,
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    assert cli.main(["update", "dep"]) == 0
    lock = (app / "pllvm.lock").read_text()
    assert second in lock and first not in lock
    assert cli.main(["fetch"]) == 0
    head = subprocess.run(
        ["git", "-C", str(app / "vendor" / "dep"), "rev-parse", "HEAD"],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()
    assert head == second


def test_manifest_allows_duplicate_stems_in_different_directories(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text('[package]\nname = "dups"\nversion = "0.1.0"\n')
    (tmp_path / "src" / "a").mkdir(parents=True)
    (tmp_path / "src" / "b").mkdir(parents=True)
    source_a = tmp_path / "src" / "a" / "util.pll"
    source_b = tmp_path / "src" / "b" / "util.pll"
    source_a.write_text("")
    source_b.write_text("")
    document = cli.load_manifest(manifest)
    cli.validate_manifest(document, tmp_path)
    assert (
        cli._module_name("dups", tmp_path, source_a, tmp_path / "src", False)
        == "dups.a.util"
    )
    assert (
        cli._module_name("dups", tmp_path, source_b, tmp_path / "src", False)
        == "dups.b.util"
    )


def test_precompile_prunes_stale_prebuilt_modules(tmp_path, monkeypatch):
    src = tmp_path / "src"
    src.mkdir()
    keep = src / "keep.pll"
    keep.write_text("")
    cache = tmp_path / "cache"
    prebuilt = cache / "prebuilt"
    prebuilt.mkdir(parents=True)
    for name in ("keep.o", "keep.plli", "stale.o", "stale.plli"):
        (prebuilt / name).write_text("old")

    def fake_run(command, **kwargs):
        class Result:
            returncode = 0

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    assert cli.precompile_sources(tmp_path, "pkg", [keep], src, [], cache, 1) == 0
    assert (prebuilt / "keep.o").exists()
    assert (prebuilt / "keep.plli").exists()
    assert not (prebuilt / "stale.o").exists()
    assert not (prebuilt / "stale.plli").exists()

    (prebuilt / "stale.o").write_text("old")
    assert cli.precompile_sources(tmp_path, "pkg", [], src, [], cache, 1) == 0
    assert not (prebuilt / "stale.o").exists()
    assert not (prebuilt / "keep.o").exists()


def test_patched_transitive_dependency_is_locked(tmp_path):
    import tomlkit

    leaf = tmp_path / "leaf"
    fixed = tmp_path / "fixed"
    middle = tmp_path / "middle"
    app = tmp_path / "app"
    for root, name in (
        (leaf, "leaf"),
        (fixed, "leaf"),
        (middle, "middle"),
        (app, "app"),
    ):
        root.mkdir()
        (root / "pllvm.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        )
    (middle / "pllvm.toml").write_text(
        '[package]\nname = "middle"\nversion = "0.1.0"\n'
        '[dependencies]\nleaf = { path = "../leaf" }\n'
    )
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nmiddle = { path = "../middle" }\n'
        '[patch]\nleaf = { path = "../fixed" }\n'
    )
    document = cli.load_manifest(manifest)
    cli.write_lockfile(app, document, offline=True)
    lock = tomlkit.parse((app / "pllvm.lock").read_text())
    entries = {str(entry["name"]): entry for entry in lock["package"]}
    assert entries["leaf"]["source"] == "path"
    assert entries["leaf"]["path"] == "../fixed"
    assert entries["middle"]["dependencies"] == ["leaf"]
    cli.ensure_lock(app, document, offline=True)


def test_lock_validation_rejects_missing_transitive_package(tmp_path):
    import tomlkit

    root = tmp_path / "app"
    root.mkdir()
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nmiddle = { path = "../middle" }\n'
    )
    lock = tomlkit.document()
    lock["version"] = 1
    packages = tomlkit.array()
    packages.append(tomlkit.inline_table())
    packages[-1]["name"] = "middle"
    packages[-1]["source"] = "path"
    packages[-1]["path"] = "../middle"
    packages[-1]["dependencies"] = ["leaf"]
    lock["package"] = packages
    (root / "pllvm.lock").write_text(tomlkit.dumps(lock))
    document = cli.load_manifest(manifest)
    try:
        cli.ensure_lock(root, document, offline=True)
    except SystemExit as error:
        assert "which is missing" in str(error)
    else:
        raise AssertionError("missing transitive lock entry was accepted")


def test_artifact_cache_tracks_dependency_and_profile_contents(tmp_path):
    dep = tmp_path / "dep"
    app = tmp_path / "app"
    dep.mkdir()
    app.mkdir()
    (app / "src").mkdir()
    (dep / "src").mkdir()
    (dep / "src" / "lib.pll").write_text("define i32 @f() {\nentry:\n  ret i32 1\n}\n")
    (dep / "pllvm.toml").write_text(
        '[package]\nname = "dep"\nversion = "0.1.0"\n'
        '[lib]\nname = "dep"\npath = "src/lib.pll"\n'
    )
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\ndep = { path = "../dep" }\n'
        '[profile.release]\npgo = "use"\npgo-profile = "prof.data"\n'
    )
    (app / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (app / "prof.data").write_bytes(b"one")
    (app / "pllvm.lock").write_text("version = 1\npackage = []\n")
    document = cli.load_manifest(manifest)
    profile = cli.resolve_profile(document, "release")
    first = cli.artifact_cache_path(
        app, "release", None, "app", app / "src" / "main.pll", ["-O2"], profile
    )
    (dep / "src" / "lib.pll").write_text("define i32 @f() {\nentry:\n  ret i32 2\n}\n")
    second = cli.artifact_cache_path(
        app, "release", None, "app", app / "src" / "main.pll", ["-O2"], profile
    )
    assert first != second
    (app / "prof.data").write_bytes(b"two")
    third = cli.artifact_cache_path(
        app, "release", None, "app", app / "src" / "main.pll", ["-O2"], profile
    )
    assert second != third


def test_lock_records_renamed_dependency_names(tmp_path):
    import tomlkit

    dep = tmp_path / "dep"
    app = tmp_path / "app"
    dep.mkdir()
    app.mkdir()
    (dep / "pllvm.toml").write_text('[package]\nname = "actual"\nversion = "0.1.0"\n')
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nrenamed = { path = "../dep", package = "actual" }\n'
    )
    document = cli.load_manifest(manifest)
    cli.write_lockfile(app, document, offline=True)
    lock = tomlkit.parse((app / "pllvm.lock").read_text())
    entries = {str(entry["name"]): entry for entry in lock["package"]}
    assert entries["actual"]["source"] == "path"
    assert entries["actual"]["dependencies"] == []
    cli.ensure_lock(app, document, offline=True)


def test_fresh_git_graph_fetches_transitive_packages(tmp_path, monkeypatch):
    import subprocess

    import tomlkit

    def make_repo(path, name, manifest_extra=""):
        path.mkdir()
        (path / "pllvm.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\n' + manifest_extra
        )
        subprocess.run(["git", "init"], cwd=path, check=True, capture_output=True)
        subprocess.run(
            ["git", "config", "user.email", "test@example.com"], cwd=path, check=True
        )
        subprocess.run(["git", "config", "user.name", "Test"], cwd=path, check=True)
        subprocess.run(["git", "add", "."], cwd=path, check=True)
        subprocess.run(
            ["git", "commit", "-m", "init"], cwd=path, check=True, capture_output=True
        )

    leaf = tmp_path / "leaf"
    make_repo(leaf, "leaf")
    middle = tmp_path / "middle"
    make_repo(middle, "middle", f'[dependencies]\nleaf = {{ git = "{leaf}" }}\n')
    app = tmp_path / "app"
    app.mkdir()
    manifest = app / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        f'[dependencies]\nmiddle = {{ git = "{middle}" }}\n'
    )
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(tmp_path / "git-cache"))
    document = cli.load_manifest(manifest)
    cli.fetch_dependency_graph(app, document, {}, False)
    cli.write_lockfile(app, document, offline=False)
    lock = tomlkit.parse((app / "pllvm.lock").read_text())
    entries = {str(entry["name"]): entry for entry in lock["package"]}
    assert entries["middle"]["dependencies"] == ["leaf"]
    assert entries["leaf"]["source"] == "git"
    assert entries["leaf"]["commit"]
    cli.ensure_lock(app, document, offline=True)


def test_feature_resolution_optional_and_dependency_features(tmp_path):

    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        "[dependencies]\n"
        'imp = { path = "../imp" }\n'
        'opt = { path = "../opt", optional = true }\n'
        "[features]\n"
        "default = []\n"
        'fast = ["opt", "imp/fancy"]\n'
    )
    document = cli.load_manifest(manifest)
    selection = cli.resolve_features(document, ["fast"])
    assert "fast" in selection.active
    assert "opt" in selection.enabled_dependencies
    assert "imp" in selection.enabled_dependencies
    assert selection.dep_features["imp"] == {"fancy"}

    default = cli.resolve_features(document, [])
    assert "opt" not in default.enabled_dependencies
    try:
        cli.resolve_features(document, ["missing"])
    except SystemExit as error:
        assert "unknown feature" in str(error)
    else:
        raise AssertionError("unknown feature was accepted")


def test_explicit_feature_disables_optional_implicit_feature(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nopt = { path = "../opt", optional = true }\n'
        '[features]\ndefault = ["dep:opt"]\n'
    )
    document = cli.load_manifest(manifest)
    selection = cli.resolve_features(document, [])
    assert "opt" not in selection.active
    assert "opt" in selection.enabled_dependencies


def test_target_discovery_and_required_features(tmp_path):
    root = tmp_path / "app"
    (root / "src").mkdir(parents=True)
    (root / "tests").mkdir()
    (root / "benches").mkdir()
    (root / "examples").mkdir()
    (root / "src" / "main.pll").write_text("")
    (root / "tests" / "smoke.pll").write_text("")
    (root / "tests" / "helper.pll").write_text("")
    (root / "benches" / "speed.pll").write_text("")
    (root / "examples" / "demo.pll").write_text("")
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[[test]]\nname = "gated"\npath = "tests/helper.pll"\n'
        'required-features = ["extra"]\n'
        '[[example]]\nname = "named"\npath = "examples/demo.pll"\n'
        "[features]\nextra = []\n"
    )
    document = cli.load_manifest(manifest)
    targets = cli.collect_targets(document, root)
    kinds = {(target.kind, target.name) for target in targets}
    assert ("bin", "app") in kinds
    assert ("test", "gated") in kinds
    assert ("test", "smoke") in kinds
    assert ("bench", "speed") in kinds
    assert ("example", "named") in kinds
    selection = cli.resolve_features(document, [])
    selected, missing = cli._filter_required_features(
        [target for target in targets if target.kind == "test"], selection.active
    )
    assert [target.name for target in selected] == ["smoke"]
    assert missing == ["extra"]


def test_workspace_members_lock_and_output(tmp_path, monkeypatch):
    root = tmp_path / "ws"
    (root / "crates" / "a" / "src").mkdir(parents=True)
    (root / "crates" / "b" / "src").mkdir(parents=True)
    (root / "pllvm.toml").write_text(
        '[workspace]\nmembers = ["crates/*"]\ndefault-members = ["crates/a"]\n'
    )
    for name in ("a", "b"):
        (root / "crates" / name / "pllvm.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        )
    document = cli.load_manifest(root / "pllvm.toml")
    members = cli.workspace_members(root, document)
    assert [member.name for member in members] == ["a", "b"]
    assert [
        member.name for member in cli.workspace_default_members(root, document)
    ] == ["a"]
    assert (
        cli.package_output_dir(root / "crates" / "a", "dev", None)
        == root / "build" / "dev" / "a"
    )
    args = cli.build_parser().parse_args(["build"])
    workspace, selected = cli.workspace_selection(root / "crates" / "b", args)
    assert workspace == root
    assert selected == [(root / "crates" / "b").resolve()]
    args = cli.build_parser().parse_args(["build", "--workspace"])
    workspace, selected = cli.workspace_selection(root, args)
    assert workspace == root
    assert [member.name for member in selected] == ["a", "b"]


def test_workspace_lock_document_normalizes_external_paths(tmp_path):
    root = tmp_path / "ws"
    member = root / "crates" / "a"
    external = tmp_path / "external"
    member.mkdir(parents=True)
    external.mkdir()
    (root / "pllvm.toml").write_text('[workspace]\nmembers = ["crates/a"]\n')
    (member / "pllvm.toml").write_text(
        '[package]\nname = "a"\nversion = "0.1.0"\n'
        '[dependencies]\next = { path = "../../../external" }\n'
    )
    document = cli._workspace_lock_document(root)
    assert document["dependencies"]["ext"]["path"] == str(external.resolve())


def test_profile_package_override():
    import tomlkit

    document = tomlkit.parse(
        "[profile.release]\nopt-level = 2\n"
        '[profile.release.package.a]\nopt-level = 3\nlto = "thin"\n'
    )
    plain = cli.resolve_profile(document, "release")
    overridden = cli.resolve_profile(document, "release", "a")
    assert plain["opt-level"] == 2
    assert overridden["opt-level"] == 3
    assert overridden["lto"] == "thin"


def test_add_optional_dependency(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    monkeypatch.chdir(root)
    assert (
        cli.main(
            ["add", "extra", "--git", "https://example/x", "--tag", "v1", "--optional"]
        )
        == 0
    )
    text = (root / "pllvm.toml").read_text()
    assert "optional = true" in text


def test_explicit_target_source_must_exist(tmp_path):
    root = tmp_path / "app"
    root.mkdir()
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[[bench]]\nname = "speed"\npath = "benches/speed.pll"\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.collect_targets(document, root)
    except SystemExit as error:
        assert "bench target 'speed' source 'benches/speed.pll'" in str(error)
        assert "does not exist" in str(error)
    else:
        raise AssertionError("missing target source was accepted")


def test_malformed_toml_is_reported(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text('[package\nname = "broken"\n')
    try:
        cli.load_manifest(manifest)
    except SystemExit as error:
        assert "failed to parse manifest" in str(error)
        assert "pllvm.toml" in str(error)
    else:
        raise AssertionError("malformed manifest was accepted")
    lock = tmp_path / "pllvm.lock"
    lock.write_text("[version\n")
    try:
        cli.load_lockfile(lock)
    except SystemExit as error:
        assert "failed to parse lockfile" in str(error)
    else:
        raise AssertionError("malformed lockfile was accepted")


def test_new_rejects_existing_file(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    (tmp_path / "file").write_text("")
    try:
        cli.main(["new", "file"])
    except SystemExit as error:
        assert "not a directory" in str(error)
    else:
        raise AssertionError("new accepted an existing file")


def test_export_rejects_symbolic_link(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    target = tmp_path / "real"
    target.mkdir()
    link = tmp_path / "link"
    link.symlink_to(target, target_is_directory=True)
    monkeypatch.chdir(tmp_path / "app")
    try:
        cli.main(["export", "-o", str(link)])
    except SystemExit as error:
        assert "symbolic link" in str(error)
    else:
        raise AssertionError("export followed a symbolic link")


def test_vendor_rejects_path_dependency_that_contains_vendor(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text() + '\n[dependencies]\napp = { path = "." }\n'
    )
    monkeypatch.chdir(root)
    try:
        cli.main(["vendor"])
    except SystemExit as error:
        assert "overlaps the vendor directory" in str(error)
    else:
        raise AssertionError("vendor copied a dependency that contains vendor")


def test_weak_dependency_features_apply_after_strong_requests(tmp_path):
    manifest = tmp_path / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "app"\nversion = "0.1.0"\n'
        '[dependencies]\nopt = { path = "../opt", optional = true }\n'
        "[features]\n"
        "default = []\n"
        'weak = ["opt?/fancy"]\n'
        'strong = ["dep:opt"]\n'
    )
    document = cli.load_manifest(manifest)
    selection = cli.resolve_features(document, ["weak", "strong"])
    assert "opt" in selection.enabled_dependencies
    assert selection.dep_features["opt"] == {"fancy"}

    # A weak request without an enabling request stays disabled.
    selection = cli.resolve_features(document, ["weak"])
    assert "opt" not in selection.enabled_dependencies
    assert "opt" not in selection.dep_features


def test_build_environment_reports_host_triple(tmp_path, monkeypatch):
    monkeypatch.setattr(build, "host_target_triple", lambda: "x86_64-test-linux")
    document = {"package": {"name": "app", "version": "0.1.0"}}
    environment = cli._build_environment(document, tmp_path, "dev", {}, None, 2)
    assert environment["PLLVM_HOST"] == "x86_64-test-linux"


def test_fetch_reports_git_failure_without_traceback(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text()
        + '\n[dependencies]\nmissing = { git = "/nonexistent/repo", tag = "v1" }\n'
    )
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(tmp_path / "git-cache"))
    monkeypatch.chdir(root)
    try:
        cli.main(["fetch"])
    except SystemExit as error:
        message = str(error)
        assert "failed" in message
        assert "cloning" in message or "fetching" in message or "check" in message
    else:
        raise AssertionError("fetch accepted an unreachable git remote")


def test_offline_fetch_without_cache_reports_missing_dependency(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text()
        + '\n[dependencies]\nmissing = { git = "/nonexistent/repo", tag = "v1" }\n'
    )
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(tmp_path / "git-cache"))
    monkeypatch.chdir(root)
    try:
        cli.main(["fetch", "--offline"])
    except SystemExit as error:
        assert "not vendored or cached" in str(error)
        assert "--offline" in str(error)
    else:
        raise AssertionError("offline fetch accepted an uncached dependency")


def test_metadata_no_deps_does_not_resolve_git_dependencies(
    tmp_path, monkeypatch, capsys
):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text()
        + '\n[dependencies]\nmissing = { git = "/nonexistent/repo", tag = "v1" }\n'
    )
    monkeypatch.setenv("PLLVM_GIT_CACHE", str(tmp_path / "git-cache"))
    monkeypatch.chdir(root)

    def fail_git(command, *args, **kwargs):
        if command and command[0] == "git":
            raise AssertionError("metadata --no-deps invoked git")
        raise AssertionError(f"unexpected command {command}")

    monkeypatch.setattr(subprocess, "run", fail_git)
    assert cli.main(["metadata", "--no-deps"]) == 0
    output = capsys.readouterr().out
    import json

    metadata = json.loads(output[output.index("{") :])
    assert [package["name"] for package in metadata["packages"]] == ["app"]
    assert metadata["packages"][0]["dependencies"] == []


def test_profile_cfg_flags_include_debug_assertions():
    dev = {"opt-level": 0, "debug": True, "debug-assertions": True}
    assert cli._profile_cfg_flags("dev", dev) == [
        "profile=dev",
        "debug_assertions",
    ]
    release = {"opt-level": 2, "debug": False, "debug-assertions": False}
    assert cli._profile_cfg_flags("release", release) == ["profile=release"]
    overridden = ["profile=dev", "custom=1"]
    assert (
        cli._profile_cfg_flags(
            "dev",
            {
                "debug-assertions": True,
                "cfg": {"debug-assertions": False, "custom": 1},
            },
        )
        == overridden
    )


def test_build_script_receives_build_dependencies(tmp_path):
    root = tmp_path / "app"
    root.mkdir()
    script = root / "build.py"
    script.write_text(
        "from pathlib import Path\n\n"
        "def build(ctx):\n"
        "    Path('deps.txt').write_text(\n"
        "        ','.join(sorted(ctx.build_dependencies)) + ':'\n"
        "        + ctx.build_dependencies.get('gen', '')\n"
        "    )\n"
    )
    out_dir = root / "build"
    context = cli.BuildContext(
        root, "app", "dev", None, out_dir, ["profile=dev"], {}, []
    )
    dependency = root / "gen"
    context.build_dependencies = {"gen": str(dependency)}
    cli.run_build_script(script, context, cli.resolve_build_python(None))
    assert (root / "deps.txt").read_text() == f"gen:{dependency}"


def test_offline_vendored_dependency_missing_commit_is_reported(tmp_path, monkeypatch):
    import subprocess

    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text()
        + '\n[dependencies]\ndep = { git = "https://example.invalid/dep", rev = "deadbeef" }\n'
    )
    vendor = root / "vendor" / "dep"
    vendor.mkdir(parents=True)
    subprocess.run(["git", "init", "-q"], cwd=vendor, check=True)
    (root / "pllvm.lock").write_text(
        'version = 1\npackage = [{name = "dep", source = "git", '
        'dependencies = [], git = "https://example.invalid/dep", '
        'rev = "deadbeef", commit = "deadbeef"}]\n'
    )
    monkeypatch.chdir(root)
    try:
        cli.main(["build", "--offline"])
    except SystemExit as error:
        message = str(error)
        assert "deadbeef" in message
        assert "--offline" in message
    else:
        raise AssertionError(
            "offline build accepted a vendored checkout at the wrong commit"
        )


def test_vendor_reports_missing_path_dependency(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    root = tmp_path / "app"
    manifest = root / "pllvm.toml"
    manifest.write_text(
        manifest.read_text() + '\n[dependencies]\nmissing = { path = "../missing" }\n'
    )
    monkeypatch.chdir(root)
    try:
        cli.main(["vendor"])
    except SystemExit as error:
        assert "path dependency 'missing'" in str(error)
        assert "does not exist" in str(error)
    else:
        raise AssertionError("vendor accepted a missing path dependency")


def test_new_rejects_both_lib_and_bin(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    try:
        cli.main(["new", "app", "--lib", "--bin"])
    except SystemExit as error:
        assert "choose --lib or --bin" in str(error)
    else:
        raise AssertionError("new accepted both --lib and --bin")


def test_crate_type_parsing_and_validation(tmp_path):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text("")
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[lib]\nname = "pkg"\npath = "src/lib.pll"\n'
        'crate-type = ["lib", "staticlib", "dylib"]\n'
    )
    document = cli.load_manifest(manifest)
    targets = cli.collect_targets(document, root)
    lib = next(target for target in targets if target.is_library)
    assert lib.crate_types == ("lib", "staticlib", "dylib")

    manifest.write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[lib]\npath = "src/lib.pll"\ncrate-type = "dylib"\n'
    )
    document = cli.load_manifest(manifest)
    lib = next(
        target for target in cli.collect_targets(document, root) if target.is_library
    )
    assert lib.crate_types == ("dylib",)

    for value, message in (
        ('["bogus"]', "unknown crate-type"),
        ('["dylib", "dylib"]', "duplicate crate-type"),
        ("[]", "must not be empty"),
        ("[1]", "must be a string or a list"),
    ):
        manifest.write_text(
            '[package]\nname = "pkg"\nversion = "0.1.0"\n'
            f'[lib]\npath = "src/lib.pll"\ncrate-type = {value}\n'
        )
        document = cli.load_manifest(manifest)
        try:
            cli.collect_targets(document, root)
        except SystemExit as error:
            assert message in str(error)
        else:
            raise AssertionError(f"crate-type {value} was accepted")


def test_library_artifact_names():
    assert cli.library_artifact_name("foo", "staticlib", "windows") == "foo.lib"
    assert cli.library_artifact_name("foo", "staticlib", "unix") == "libfoo.a"
    assert cli.library_artifact_name("foo", "staticlib", "darwin") == "libfoo.a"
    assert cli.library_artifact_name("foo", "dylib", "windows") == "foo.dll"
    assert cli.library_artifact_name("foo", "dylib", "unix") == "libfoo.so"
    assert cli.library_artifact_name("foo", "dylib", "darwin") == "libfoo.dylib"
    assert cli.library_artifact_name("foo", "lib", "unix") is None
    assert cli.target_platform("x86_64-pc-windows-msvc") == "windows"
    assert cli.target_platform("aarch64-apple-darwin") == "darwin"
    assert cli.target_platform("aarch64-unknown-linux-gnu") == "unix"


def test_build_produces_static_and_shared_artifacts(tmp_path, monkeypatch):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text(
        "define i32 @answer() {\nentry:\n  ret i32 42\n}\n"
    )
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[lib]\nname = "pkg"\npath = "src/lib.pll"\n'
        'crate-type = ["lib", "staticlib", "dylib"]\n'
    )
    calls = []

    def fake_run(command, cwd=None, env=None, **kwargs):
        calls.append(list(command))
        if "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("artifact")
            if "--shared" in command:
                Path(str(output) + ".lib").write_text("import")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "pkg.h").write_text("/* header */")

        class Result:
            returncode = 0
            stdout = ""

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    assert cli.main(["build"]) == 0

    commands = [call for call in calls if call and call[0] == "pllvm"]
    assert any("--static-lib" in command for command in commands)
    assert any("--shared" in command for command in commands)

    metadata = json.loads((root / "build" / "dev" / "build.json").read_text())
    platform = cli.target_platform(None)
    artifacts = metadata["artifacts"]["pkg"]
    assert Path(artifacts["staticlib"]).name == cli.library_artifact_name(
        "pkg", "staticlib", platform
    )
    assert Path(artifacts["dylib"]).name == cli.library_artifact_name(
        "pkg", "dylib", platform
    )
    assert Path(artifacts["staticlib"]).is_file()
    assert Path(artifacts["dylib"]).is_file()
    if platform == "windows":
        assert Path(artifacts["importlib"]).name == (
            cli.library_artifact_name("pkg", "dylib", platform) + ".lib"
        )
        assert Path(artifacts["importlib"]).is_file()


def test_bin_subsystem_parsing_and_validation(tmp_path):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text("")
    manifest = root / "pllvm.toml"
    manifest.write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "gui"\npath = "src/main.pll"\nsubsystem = "windows"\n'
    )
    document = cli.load_manifest(manifest)
    target = next(
        target for target in cli.collect_targets(document, root) if target.kind == "bin"
    )
    assert target.subsystem == "windows"

    manifest.write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "gui"\npath = "src/main.pll"\nsubsystem = "bogus"\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.collect_targets(document, root)
    except SystemExit as error:
        assert "subsystem must be" in str(error)
    else:
        raise AssertionError("unknown subsystem was accepted")

    manifest.write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[lib]\npath = "src/main.pll"\nsubsystem = "windows"\n'
    )
    document = cli.load_manifest(manifest)
    try:
        cli.collect_targets(document, root)
    except SystemExit as error:
        assert "cannot set subsystem" in str(error)
    else:
        raise AssertionError("library subsystem was accepted")


def test_build_forwards_windows_subsystem(tmp_path, monkeypatch):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "pkg"\npath = "src/main.pll"\n'
        'subsystem = "windows"\n'
    )
    calls = []

    def fake_run(command, cwd=None, env=None, **kwargs):
        calls.append(list(command))
        if "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "pkg.h").write_text("/* header */")

        class Result:
            returncode = 0
            stdout = ""

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.setattr(build, "target_platform", lambda target: "windows")
    monkeypatch.chdir(root)
    assert cli.main(["build"]) == 0
    compiler_calls = [call for call in calls if call and call[0] == "pllvm"]
    assert any(
        "--subsystem" in command
        and command[command.index("--subsystem") + 1] == "windows"
        for command in compiler_calls
    )


def test_metadata_reports_crate_types(tmp_path, monkeypatch, capsys):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text("")
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[lib]\nname = "pkg"\npath = "src/lib.pll"\n'
        'crate-type = ["dylib", "staticlib"]\n'
    )
    monkeypatch.chdir(root)
    assert cli.main(["metadata", "--no-deps"]) == 0
    output = capsys.readouterr().out
    metadata = json.loads(output[output.index("{") :])
    lib = next(
        package["targets"][0]
        for package in metadata["packages"]
        if package["targets"][0]["kind"] == ["lib"]
    )
    assert lib["crate_types"] == ["dylib", "staticlib"]


def test_build_links_native_sources_and_resources(tmp_path, monkeypatch):
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "src" / "helper.c").write_text("int native_value(void) { return 42; }\n")
    (root / "src" / "app.rc").write_text("1 RCDATA\nBEGIN\n  0x41\nEND\n")
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "pkg"\npath = "src/main.pll"\n'
        '[build]\nsources = ["src/helper.c"]\nresources = ["src/app.rc"]\n'
    )
    commands = []

    def fake_run(command, cwd=None, env=None, **kwargs):
        commands.append(list(command))
        executable = Path(command[0]).name
        stdout = ""
        if executable == "fake-clang":
            if "-dumpmachine" in command:
                stdout = "x86_64-pc-windows-msvc"
            else:
                Path(command[command.index("-o") + 1]).write_text("object")
        elif executable == "fake-rc":
            Path(command[command.index("/FO") + 1]).write_text("resource")
        elif "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
            if "--emit-header-dir" in command:
                directory = Path(command[command.index("--emit-header-dir") + 1])
                directory.mkdir(parents=True, exist_ok=True)
                (directory / "pkg.h").write_text("/* header */")

        class Result:
            returncode = 0

        Result.stdout = stdout
        return Result()

    monkeypatch.setenv("PLLVM_CLANG", "fake-clang")
    monkeypatch.setenv("PLLVM_RC", "fake-rc")
    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    assert cli.main(["build", "--target", "x86_64-pc-windows-msvc"]) == 0
    compiles = [
        command for command in commands if Path(command[0]).name == "fake-clang"
    ]
    assert compiles and "-c" in compiles[0]
    assert any(str(path).endswith("helper.c") for path in compiles[0])
    resources = [command for command in commands if Path(command[0]).name == "fake-rc"]
    assert resources and resources[0][-1].endswith("app.rc")
    link = next(command for command in commands if command[0] == "pllvm")
    assert any(argument.endswith("helper.o") for argument in link)
    assert any(argument.endswith("app.res") for argument in link)
    assert "-Xlinker" in link


def test_build_uses_config_target_and_target_dir(tmp_path, monkeypatch):
    home = tmp_path / "home"
    home.mkdir()
    monkeypatch.setenv("PLLVM_HOME", str(home))
    root = tmp_path / "pkg"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text(
        "define i32 @main() {\nentry:\n  ret i32 0\n}\n"
    )
    (root / "pllvm.toml").write_text(
        '[package]\nname = "pkg"\nversion = "0.1.0"\n'
        '[[bin]]\nname = "pkg"\npath = "src/main.pll"\n'
    )
    (root / ".pllvm").mkdir()
    (root / ".pllvm" / "config.toml").write_text(
        '[build]\ntarget-dir = "artifacts"\ntarget = "test-target"\n'
    )

    def fake_run(command, cwd=None, env=None, **kwargs):
        if "--module-path" in command and "-o" in command:
            output = Path(command[command.index("-o") + 1])
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("binary")
        if "--emit-header-dir" in command:
            directory = Path(command[command.index("--emit-header-dir") + 1])
            directory.mkdir(parents=True, exist_ok=True)
            (directory / "pkg.h").write_text("/* header */\n")

        class Result:
            returncode = 0

        return Result()

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.chdir(root)
    assert cli.main(["build", "--quiet"]) == 0
    assert (root / "artifacts" / "dev" / "test-target" / "pkg").is_file()
