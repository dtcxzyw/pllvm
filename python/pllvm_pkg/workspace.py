"""Workspace discovery, manifests, and package paths."""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import tomlkit

from .config import DEFAULT_TARGET_DIR, active_config

MANIFEST = "pllvm.toml"


LOCKFILE = "pllvm.lock"


_WORKSPACE_CACHE: dict[Path, Path | None] = {}


_PACKAGE_NAME_CACHE: dict[Path, str] = {}


def workspace_table(document) -> dict | None:
    table = document.get("workspace")
    return table if isinstance(table, dict) else None


def find_workspace_root(start: Path) -> Path | None:
    current = start.resolve()
    key = current
    if key in _WORKSPACE_CACHE:
        return _WORKSPACE_CACHE[key]
    found: Path | None = None
    cursor = current
    while True:
        manifest = cursor / MANIFEST
        if manifest.exists():
            try:
                document = load_manifest(manifest)
            except (OSError, SystemExit):
                document = None
            if document is not None and workspace_table(document) is not None:
                found = cursor
        if cursor.parent == cursor:
            break
        cursor = cursor.parent
    _WORKSPACE_CACHE[key] = found
    return found


def _workspace_patterns(root: Path, values) -> list[Path]:
    paths: list[Path] = []
    if isinstance(values, str):
        values = [values]
    if not isinstance(values, list):
        return paths
    for value in values:
        pattern = str(value)
        candidate = root / pattern
        matches = [candidate] if candidate.exists() else []
        if not matches:
            try:
                matches = sorted(root.glob(pattern))
            except (OSError, ValueError):
                matches = []
        for match in matches:
            resolved = match.resolve()
            if (resolved / MANIFEST).exists() and resolved not in paths:
                paths.append(resolved)
    return paths


def workspace_members(root: Path, document=None) -> list[Path]:
    root = root.resolve()
    if document is None:
        document = load_manifest(root / MANIFEST)
    table = workspace_table(document)
    if table is None:
        return [root] if (root / MANIFEST).exists() else []
    members = _workspace_patterns(root, table.get("members", []))
    package = document.get("package")
    if isinstance(package, dict) and root not in members:
        members.insert(0, root)
    excluded = set(_workspace_patterns(root, table.get("exclude", [])))
    return [member for member in members if member not in excluded]


def workspace_default_members(root: Path, document=None) -> list[Path]:
    root = root.resolve()
    if document is None:
        document = load_manifest(root / MANIFEST)
    table = workspace_table(document)
    if table is None:
        return [root]
    selected = _workspace_patterns(root, table.get("default-members", []))
    if selected:
        members = set(workspace_members(root, document))
        return [member for member in selected if member in members]
    return workspace_members(root, document)


def workspace_root_for_package(root: Path) -> Path | None:
    root = root.resolve()
    workspace = find_workspace_root(root)
    if workspace is None:
        return None
    if workspace == root:
        return workspace
    document = load_manifest(workspace / MANIFEST)
    return workspace if root in set(workspace_members(workspace, document)) else None


def lock_root(root: Path) -> Path:
    return workspace_root_for_package(root) or root.resolve()


def vendor_root(root: Path) -> Path:
    return lock_root(root)


def package_name_for(root: Path) -> str:
    root = root.resolve()
    cached = _PACKAGE_NAME_CACHE.get(root)
    if cached is not None:
        return cached
    manifest = root / MANIFEST
    if manifest.exists():
        document = load_manifest(manifest)
        name = str(document.get("package", {}).get("name", root.name))
    else:
        name = root.name
    _PACKAGE_NAME_CACHE[root] = name
    return name


def package_is_workspace_member(root: Path) -> bool:
    root = root.resolve()
    workspace = find_workspace_root(root)
    if workspace is None:
        return False
    document = load_manifest(workspace / MANIFEST)
    return root in set(workspace_members(workspace, document))


def compiler() -> str:
    return os.environ.get("PLLVM_COMPILER", "pllvm")


_HOST_TRIPLE: str | None = None


def host_target_triple() -> str:
    """Return the clang host triple used for native builds."""
    global _HOST_TRIPLE
    if _HOST_TRIPLE is not None:
        return _HOST_TRIPLE
    candidate = os.environ.get("PLLVM_CLANG") or shutil.which("clang")
    if not candidate:
        _HOST_TRIPLE = ""
        return _HOST_TRIPLE
    try:
        result = subprocess.run(
            [candidate, "-dumpmachine"], capture_output=True, text=True
        )
    except OSError:
        _HOST_TRIPLE = ""
        return _HOST_TRIPLE
    _HOST_TRIPLE = result.stdout.strip() if result.returncode == 0 else ""
    return _HOST_TRIPLE


def find_manifest(start: Path) -> Path:
    current = start.resolve()
    while True:
        candidate = current / MANIFEST
        if candidate.exists():
            return candidate
        if current.parent == current:
            raise SystemExit("pllvm: no pllvm.toml found")
        current = current.parent


def resolve_manifest(args=None, start: Path | None = None) -> Path:
    """Locate the manifest, honoring ``--manifest-path``."""
    value = getattr(args, "manifest_path", None) if args is not None else None
    if value:
        path = Path(str(value)).expanduser()
        if path.is_dir():
            path = path / MANIFEST
        if not path.is_file():
            raise SystemExit(f"pllvm: manifest '{path}' does not exist")
        return path.resolve()
    return find_manifest(Path.cwd() if start is None else start)


def package_start(args=None, start: Path | None = None) -> Path:
    """Return the directory package discovery starts from."""
    value = getattr(args, "manifest_path", None) if args is not None else None
    if value:
        return resolve_manifest(args).parent
    return Path.cwd() if start is None else start


def _parse_toml(path: Path, kind: str) -> tomlkit.TOMLDocument:
    try:
        return tomlkit.parse(path.read_text())
    except tomlkit.exceptions.ParseError as error:
        raise SystemExit(f"pllvm: failed to parse {kind} '{path}': {error}") from None


def load_manifest(path: Path) -> tomlkit.TOMLDocument:
    return _parse_toml(path, "manifest")


def load_lockfile(path: Path) -> tomlkit.TOMLDocument:
    return _parse_toml(path, "lockfile")


def save_manifest(path: Path, document: tomlkit.TOMLDocument) -> None:
    path.write_text(tomlkit.dumps(document))


def target_directory(root: Path) -> Path:
    """Return the base build directory for a package or workspace."""
    config = active_config()
    if config.target_dir is not None:
        return config.target_dir
    workspace = workspace_root_for_package(root)
    return (workspace or root.resolve()) / DEFAULT_TARGET_DIR


def package_output_dir(root: Path, profile: str, target: str | None) -> Path:
    directory = target_directory(root) / profile
    if target:
        safe = "".join(
            character if character.isalnum() or character in "-_." else "_"
            for character in target
        )
        directory = directory / safe
    if workspace_root_for_package(root) is not None:
        return directory / package_name_for(root)
    return directory


def _hash_tree(digest, directory: Path) -> None:
    if not directory.is_dir():
        return
    for path in sorted(p for p in directory.rglob("*") if p.is_file()):
        digest.update(str(path.relative_to(directory)).encode())
        try:
            digest.update(path.read_bytes())
        except OSError:
            digest.update(b"<unreadable>")
        digest.update(b"\0")


def host_executable(path: Path) -> Path:
    """Match the name clang produces for a Windows executable target."""
    if os.name == "nt" and not path.suffix:
        return path.with_suffix(".exe")
    return path


def _remove_path(path: Path) -> None:
    """Remove a file, symlink, or directory without following symlinks."""
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.exists():
        shutil.rmtree(path)
