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
                # Discover the workspace from raw manifests. Fully loaded
                # manifests resolve workspace inheritance, which needs the
                # workspace root, so discovery must not call load_manifest.
                document = _parse_toml(manifest, "manifest")
            except (OSError, SystemExit):
                document = None
            if document is not None and workspace_table(document) is not None:
                found = cursor
        if cursor.parent == cursor:
            break
        cursor = cursor.parent
    _WORKSPACE_CACHE[key] = found
    return found


def _copy_toml_value(value):
    if isinstance(value, dict):
        table = tomlkit.inline_table()
        for key, entry in value.items():
            table[str(key)] = _copy_toml_value(entry)
        return table
    if isinstance(value, list):
        return [_copy_toml_value(entry) for entry in value]
    return value


def _workspace_manifest(root: Path) -> tuple[Path, tomlkit.TOMLDocument] | None:
    workspace = find_workspace_root(root)
    if workspace is None:
        return None
    return workspace, _parse_toml(workspace / MANIFEST, "manifest")


def _workspace_package_template(root: Path) -> dict | None:
    lookup = _workspace_manifest(root)
    if lookup is None:
        return None
    _, document = lookup
    table = document.get("workspace")
    if not isinstance(table, dict):
        return None
    package = table.get("package")
    return package if isinstance(package, dict) else None


def _dependency_table_entries(document):
    """Yield dependency table mappings with their target condition."""
    for table in ("dependencies", "dev-dependencies", "build-dependencies"):
        entries = document.get(table)
        if isinstance(entries, dict):
            yield str(table), None, entries
    targets = document.get("target")
    if not isinstance(targets, dict):
        return
    for condition, group in targets.items():
        if not isinstance(group, dict):
            continue
        for table in ("dependencies", "dev-dependencies", "build-dependencies"):
            entries = group.get(table)
            if isinstance(entries, dict):
                yield str(table), str(condition), entries


def _workspace_dependency_template(root: Path, name: str):
    lookup = _workspace_manifest(root)
    if lookup is None:
        raise SystemExit(
            f"pllvm: dependency '{name}' sets workspace = true outside a workspace"
        )
    _, document = lookup
    table = document.get("workspace")
    dependencies = table.get("dependencies") if isinstance(table, dict) else None
    if not isinstance(dependencies, dict):
        raise SystemExit(
            f"pllvm: dependency '{name}' sets workspace = true, but "
            "[workspace.dependencies] is not defined"
        )
    template = dependencies.get(name)
    if template is None:
        raise SystemExit(
            f"pllvm: dependency '{name}' sets workspace = true, but "
            "[workspace.dependencies] has no entry for it"
        )
    return lookup[0], template


def _merge_workspace_dependency(name: str, spec: dict, workspace: Path, template):
    overrides = set(spec) - {"workspace", "features", "optional", "default-features"}
    if overrides:
        key = sorted(overrides)[0]
        raise SystemExit(
            f"pllvm: dependency '{name}' cannot override '{key}' when workspace = true"
        )
    if not isinstance(template, dict):
        if "features" in spec or "optional" in spec or "default-features" in spec:
            raise SystemExit(
                f"pllvm: workspace dependency '{name}' uses a version string "
                "and cannot be extended with member options"
            )
        return template
    merged = tomlkit.inline_table()
    for key, value in template.items():
        merged[str(key)] = _copy_toml_value(value)
    if merged.get("workspace") is True:
        raise SystemExit(
            f"pllvm: [workspace.dependencies].{name} cannot set workspace = true"
        )
    if "path" in merged and not str(merged["path"]).strip():
        raise SystemExit(f"pllvm: workspace dependency '{name}' has an empty path")
    if "path" in merged and "git" not in merged:
        path = Path(str(merged["path"]))
        if not path.is_absolute():
            path = workspace / path
        merged["path"] = str(path.resolve())
    features = merged.get("features", [])
    member_features = spec.get("features", [])
    if not isinstance(features, list) or not isinstance(member_features, list):
        raise SystemExit(
            f"pllvm: workspace dependency '{name}' features must be a list"
        )
    if features or member_features:
        combined = list(dict.fromkeys([*features, *member_features]))
        merged["features"] = combined
    for key in ("optional", "default-features"):
        if key in spec:
            merged[key] = spec[key]
    return merged


def resolve_manifest_inheritance(document: tomlkit.TOMLDocument, root: Path) -> None:
    """Resolve [workspace.package] and [workspace.dependencies] inheritance."""
    package = document.get("package")
    if isinstance(package, dict):
        inherited = [
            str(key)
            for key, value in package.items()
            if isinstance(value, dict) and value.get("workspace") is True
        ]
        if inherited:
            template = _workspace_package_template(root)
            if template is None:
                raise SystemExit(
                    f"pllvm: package field '{inherited[0]}' sets workspace = true, "
                    "but [workspace.package] is not defined"
                )
            for key in inherited:
                if key not in template:
                    raise SystemExit(
                        f"pllvm: [workspace.package] does not define '{key}'"
                    )
                package[key] = _copy_toml_value(template[key])
    for _table, _condition, entries in _dependency_table_entries(document):
        for name, spec in entries.items():
            if not isinstance(spec, dict) or spec.get("workspace") is not True:
                continue
            workspace, template = _workspace_dependency_template(root, str(name))
            entries[name] = _merge_workspace_dependency(
                str(name), spec, workspace, template
            )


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


def library_root() -> Path:
    """Return the root of the pllvm library sources shipped with the toolchain."""
    configured = os.environ.get("PLLVM_LIBRARY_DIR")
    candidates: list[Path] = []
    if configured:
        candidates.append(Path(configured).expanduser())
    executable = shutil.which(compiler()) or compiler()
    executable_path = Path(executable).resolve()
    prefix = executable_path.parent.parent
    candidates.append(prefix / "share" / "pllvm" / "library")
    candidates.append(prefix / "library")
    candidates.append(Path(__file__).resolve().parents[2] / "library")
    for candidate in candidates:
        if (candidate / "test" / "harness.pll").is_file():
            return candidate.resolve()
    raise SystemExit(
        "pllvm: cannot locate the bundled library sources; set PLLVM_LIBRARY_DIR"
    )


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


def load_manifest_raw(path: Path) -> tomlkit.TOMLDocument:
    """Load a manifest without resolving workspace inheritance."""
    return _parse_toml(path, "manifest")


def load_manifest(path: Path) -> tomlkit.TOMLDocument:
    document = _parse_toml(path, "manifest")
    resolve_manifest_inheritance(document, path.parent)
    return document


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
