"""Package initialization command."""

from __future__ import annotations

import argparse
import shutil
from pathlib import Path

import tomlkit

from .commands import _find_git_root, _initialize_git
from .workspace import (
    _PACKAGE_NAME_CACHE,
    _WORKSPACE_CACHE,
    MANIFEST,
    find_workspace_root,
    load_manifest,
    save_manifest,
    workspace_members,
    workspace_table,
)

_LIBRARY_SOURCE = "define i32 @answer() {\nentry:\n  ret i32 42\n}\n"

_BINARY_SOURCE = (
    "declare i32 @puts(ptr)\n"
    "\n"
    '@msg = constant [14 x i8] c"hello, world\\00"\n'
    "\n"
    "define i32 @main() {\n"
    "entry:\n"
    "  %p = getelementptr [14 x i8], ptr @msg, i64 0, i64 0\n"
    "  %r = call i32 @puts(ptr %p)\n"
    "  ret i32 0\n"
    "}\n"
)


def _add_workspace_member(workspace: Path, root: Path) -> None:
    manifest_path = workspace / MANIFEST
    document = load_manifest(manifest_path)
    table = workspace_table(document)
    if table is None:
        return
    if root in set(workspace_members(workspace, document)):
        return
    members = table.get("members")
    if members is None or not isinstance(members, list):
        members = tomlkit.array()
        table["members"] = members
    relative = root.relative_to(workspace).as_posix()
    if relative not in members:
        members.append(relative)
    save_manifest(manifest_path, document)


def command_init(args: argparse.Namespace) -> int:
    lib = getattr(args, "lib", False)
    binary = getattr(args, "bin", False)
    if lib and binary:
        raise SystemExit("pllvm: choose --lib or --bin, not both")
    vcs = getattr(args, "vcs", "git")
    if vcs not in ("git", "none"):
        raise SystemExit(f"pllvm: unsupported version control '{vcs}'")
    requested_root = Path(getattr(args, "path", "."))
    if requested_root.exists() and not requested_root.is_dir():
        raise SystemExit(
            f"pllvm: '{requested_root}' already exists and is not a directory"
        )
    root = requested_root.resolve()
    manifest_path = root / MANIFEST
    if manifest_path.exists():
        raise SystemExit(
            f"pllvm: '{manifest_path}' already exists; refusing to overwrite "
            "an existing package"
        )
    workspace = find_workspace_root(root.parent)
    project_root = workspace if workspace is not None else root
    inside_git = _find_git_root(project_root) is not None
    if vcs == "git" and not inside_git and shutil.which("git") is None:
        raise SystemExit("pllvm: git is required for --vcs git")
    requested_root.mkdir(parents=True, exist_ok=True)

    name = getattr(args, "name", None) or root.name
    is_lib = bool(lib or (not binary and (root / "src" / "lib.pll").exists()))

    (root / "src").mkdir(parents=True, exist_ok=True)
    document = tomlkit.document()
    package = tomlkit.table()
    package["name"] = name
    package["version"] = "0.1.0"
    document["package"] = package
    if is_lib:
        entry = tomlkit.table()
        entry["name"] = name
        entry["path"] = "src/lib.pll"
        document["lib"] = entry
        source = "src/lib.pll"
    else:
        entry = tomlkit.table()
        entry["name"] = name
        entry["path"] = "src/main.pll"
        document["bin"] = [entry]
        source = "src/main.pll"
    manifest_path.write_text(tomlkit.dumps(document))
    source_path = root / source
    if not source_path.exists():
        source_path.write_text(_LIBRARY_SOURCE if is_lib else _BINARY_SOURCE)
    gitignore = root / ".gitignore"
    if not gitignore.exists():
        gitignore.write_text("/build/\n")
    if workspace is not None and workspace != root:
        _add_workspace_member(workspace, root)
    if vcs == "git" and not inside_git:
        _initialize_git(project_root)
    _WORKSPACE_CACHE.clear()
    _PACKAGE_NAME_CACHE.clear()
    print(f"created {requested_root} ({'library' if is_lib else 'binary'} '{name}')")
    return 0
