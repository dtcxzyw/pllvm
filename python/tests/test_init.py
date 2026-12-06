from __future__ import annotations

import argparse

import pytest
import tomlkit

from pllvm_pkg import cli
from pllvm_pkg.init import command_init


def _args(path=".", *, name=None, library=False, binary=False, vcs="git"):
    return argparse.Namespace(
        path=str(path), name=name, lib=library, bin=binary, vcs=vcs
    )


def _manifest(root):
    return tomlkit.parse((root / "pllvm.toml").read_text())


def test_init_creates_binary_package(tmp_path):
    root = tmp_path / "hello"
    assert command_init(_args(root)) == 0
    document = _manifest(root)
    assert document["package"]["name"] == "hello"
    assert document["package"]["version"] == "0.1.0"
    assert document["bin"][0]["name"] == "hello"
    assert document["bin"][0]["path"] == "src/main.pll"
    assert "lib" not in document
    assert "edition" not in document["package"]
    assert "dialect" not in document["package"]
    assert (root / "src" / "main.pll").exists()
    assert (root / ".gitignore").read_text() == "/build/\n"
    assert (root / ".git").is_dir()


def test_init_creates_library_package(tmp_path):
    root = tmp_path / "hello"
    assert command_init(_args(root, library=True)) == 0
    document = _manifest(root)
    assert document["lib"]["name"] == "hello"
    assert document["lib"]["path"] == "src/lib.pll"
    assert "bin" not in document
    assert (root / "src" / "lib.pll").exists()
    assert not (root / "src" / "main.pll").exists()


def test_init_accepts_existing_non_empty_directory(tmp_path):
    root = tmp_path / "existing"
    root.mkdir()
    (root / "README.md").write_text("keep me\n")
    assert command_init(_args(root, vcs="none")) == 0
    assert (root / "README.md").read_text() == "keep me\n"
    assert (root / "pllvm.toml").exists()
    assert (root / "src" / "main.pll").exists()


def test_init_rejects_existing_manifest(tmp_path):
    root = tmp_path / "package"
    root.mkdir()
    manifest = root / "pllvm.toml"
    original = '[package]\nname = "keep"\nversion = "9.9.9"\n'
    manifest.write_text(original)
    with pytest.raises(SystemExit, match="already exists"):
        command_init(_args(root, vcs="none"))
    assert manifest.read_text() == original
    assert not (root / "src").exists()
    assert not (root / ".gitignore").exists()


def test_init_preserves_existing_source(tmp_path):
    root = tmp_path / "package"
    (root / "src").mkdir(parents=True)
    source = root / "src" / "main.pll"
    original = "define i32 @main() {\nentry:\n  ret i32 7\n}\n"
    source.write_text(original)
    assert command_init(_args(root, vcs="none")) == 0
    assert source.read_text() == original
    assert _manifest(root)["bin"][0]["path"] == "src/main.pll"


def test_init_infers_library_from_existing_source(tmp_path):
    root = tmp_path / "package"
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text("")
    assert command_init(_args(root, vcs="none")) == 0
    document = _manifest(root)
    assert document["lib"]["path"] == "src/lib.pll"
    assert "bin" not in document


def test_init_infers_binary_from_existing_source(tmp_path):
    root = tmp_path / "package"
    (root / "src").mkdir(parents=True)
    (root / "src" / "main.pll").write_text("")
    assert command_init(_args(root, vcs="none")) == 0
    document = _manifest(root)
    assert document["bin"][0]["path"] == "src/main.pll"
    assert "lib" not in document


def test_init_defaults_to_binary_without_existing_sources(tmp_path):
    root = tmp_path / "package"
    assert command_init(_args(root, vcs="none")) == 0
    document = _manifest(root)
    assert document["bin"][0]["path"] == "src/main.pll"
    assert "lib" not in document


def test_init_explicit_binary_overrides_existing_library_source(tmp_path):
    root = tmp_path / "package"
    (root / "src").mkdir(parents=True)
    (root / "src" / "lib.pll").write_text("")
    assert command_init(_args(root, binary=True, vcs="none")) == 0
    document = _manifest(root)
    assert document["bin"][0]["path"] == "src/main.pll"
    assert "lib" not in document
    assert (root / "src" / "lib.pll").exists()


def test_init_rejects_lib_and_bin_together(tmp_path):
    root = tmp_path / "package"
    with pytest.raises(SystemExit, match="choose --lib or --bin"):
        command_init(_args(root, library=True, binary=True))
    assert not root.exists()


def test_init_vcs_none_skips_git(tmp_path):
    root = tmp_path / "package"
    assert command_init(_args(root, vcs="none")) == 0
    assert not (root / ".git").exists()
    assert (root / "pllvm.toml").exists()


def test_init_inside_existing_git_repository(tmp_path):
    (tmp_path / ".git").mkdir()
    root = tmp_path / "package"
    assert command_init(_args(root)) == 0
    assert not (root / ".git").exists()
    assert (root / "pllvm.toml").exists()


def test_init_adds_member_to_workspace(tmp_path):
    workspace = tmp_path / "ws"
    workspace.mkdir()
    (workspace / "pllvm.toml").write_text("[workspace]\nmembers = []\n")
    root = workspace / "apps" / "tool"
    assert command_init(_args(root)) == 0
    document = _manifest(workspace)
    assert list(document["workspace"]["members"]) == ["apps/tool"]
    assert (root / "pllvm.toml").exists()
    assert (workspace / ".git").is_dir()
    assert not (root / ".git").exists()


def test_init_does_not_duplicate_workspace_member_glob(tmp_path):
    workspace = tmp_path / "ws"
    workspace.mkdir()
    (workspace / "pllvm.toml").write_text('[workspace]\nmembers = ["apps/*"]\n')
    root = workspace / "apps" / "tool"
    assert command_init(_args(root, vcs="none")) == 0
    document = _manifest(workspace)
    assert list(document["workspace"]["members"]) == ["apps/*"]


def test_init_uses_name_option(tmp_path):
    root = tmp_path / "directory"
    assert command_init(_args(root, name="custom", vcs="none")) == 0
    assert _manifest(root)["package"]["name"] == "custom"


def test_init_is_wired_into_cli(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    assert cli.main(["init", "package", "--vcs", "none"]) == 0
    assert (tmp_path / "package" / "pllvm.toml").exists()


def test_init_defaults_to_current_directory(tmp_path, monkeypatch):
    root = tmp_path / "current"
    root.mkdir()
    monkeypatch.chdir(root)
    args = argparse.Namespace(name=None, lib=False, bin=False, vcs="none")
    assert command_init(args) == 0
    assert _manifest(root)["package"]["name"] == "current"
