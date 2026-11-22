import os
from pathlib import Path

from pllvm_pkg import cli


def test_new_binary_package(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    assert (root / "pllvm.toml").exists()
    assert (root / "src" / "main.pll").exists()
    manifest = (root / "pllvm.toml").read_text()
    assert 'name = "hello"' in manifest
    assert "[[bin]]" in manifest


def test_add_remove_and_tree(tmp_path, monkeypatch, capsys):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "hello", "--bin"]) == 0
    root = tmp_path / "hello"
    monkeypatch.chdir(root)
    assert cli.main(["add", "util", "--path", "../util"]) == 0
    manifest = (root / "pllvm.toml").read_text()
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
    assert cli.main(["add", "dep", "--path", "../dep"]) == 0
    assert manifest.read_text().startswith("# package identity")


def test_git_dependency_is_pinned(tmp_path, monkeypatch):
    import subprocess

    repo = tmp_path / "dep"
    repo.mkdir()
    subprocess.run(["git", "init"], cwd=repo, check=True, capture_output=True)
    subprocess.run(["git", "config", "user.email", "test@example.com"],
                   cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo,
                   check=True)
    (repo / "README").write_text("dep\n")
    subprocess.run(["git", "add", "README"], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-m", "init"], cwd=repo, check=True,
                   capture_output=True)

    monkeypatch.chdir(tmp_path)
    assert cli.main(["new", "app", "--bin"]) == 0
    app = tmp_path / "app"
    monkeypatch.chdir(app)
    assert cli.main(["add", "dep", "--git", str(repo)]) == 0
    assert cli.main(["fetch"]) == 0
    lock = (app / "pllvm.lock").read_text()
    assert "commit =" in lock
    assert (app / "vendor" / "dep" / ".git").is_dir()
