"""Command-line package tool. Manifest edits use tomlkit."""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

import tomlkit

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


def _workspace_lock_document(root: Path) -> tomlkit.TOMLDocument:
    document = tomlkit.document()
    dependencies = tomlkit.table()
    patches = tomlkit.table()
    root_document = load_manifest(root / MANIFEST)
    root_patches = root_document.get("patch", {})
    if isinstance(root_patches, dict):
        for name, spec in root_patches.items():
            patches[str(name)] = spec
    for member in workspace_members(root):
        manifest = member / MANIFEST
        if not manifest.exists():
            continue
        member_document = load_manifest(manifest)
        member_dependencies = member_document.get("dependencies", {})
        if isinstance(member_dependencies, dict):
            for name, spec in member_dependencies.items():
                effective = spec
                if isinstance(spec, dict) and "path" in spec and "git" not in spec:
                    resolved = (member / str(spec["path"])).resolve()
                    if package_is_workspace_member(resolved):
                        continue
                    effective = tomlkit.inline_table()
                    for key, value in spec.items():
                        effective[key] = value
                    effective["path"] = str(resolved)
                existing = dependencies.get(str(name))
                if existing is not None and dict(existing) != dict(effective):
                    raise SystemExit(
                        f"pllvm: workspace members require dependency "
                        f"'{name}' with different sources"
                    )
                dependencies[str(name)] = effective
        member_patches = member_document.get("patch", {})
        if isinstance(member_patches, dict):
            for name, spec in member_patches.items():
                patches[str(name)] = spec
    document["dependencies"] = dependencies
    document["patch"] = patches
    return document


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


def command_new(args: argparse.Namespace) -> int:
    if getattr(args, "new_lib", False) and getattr(args, "new_bin", False):
        raise SystemExit("pllvm: choose --lib or --bin, not both")
    root = Path(args.path)
    if root.exists() and not root.is_dir():
        raise SystemExit(f"pllvm: '{root}' already exists and is not a directory")
    if root.is_dir() and any(root.iterdir()):
        raise SystemExit(f"pllvm: '{root}' already exists and is not empty")
    (root / "src").mkdir(parents=True, exist_ok=True)
    name = args.name or root.name
    is_lib = bool(getattr(args, "new_lib", getattr(args, "lib", False)))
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
    (root / MANIFEST).write_text(tomlkit.dumps(document))
    source_path = root / source
    if is_lib:
        source_path.write_text("define i32 @answer() {\nentry:\n  ret i32 42\n}\n")
    else:
        source_path.write_text(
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
    workspace = find_workspace_root(root.parent.resolve())
    if workspace is not None and workspace != root.resolve():
        workspace_manifest = workspace / MANIFEST
        workspace_document = load_manifest(workspace_manifest)
        table = workspace_document.get("workspace")
        if isinstance(table, dict) and root.resolve() not in set(
            workspace_members(workspace, workspace_document)
        ):
            members = table.get("members")
            if members is None:
                members = tomlkit.array()
                table["members"] = members
            if not isinstance(members, list):
                members = tomlkit.array()
                table["members"] = members
            relative = root.resolve().relative_to(workspace).as_posix()
            if relative not in members:
                members.append(relative)
            save_manifest(workspace_manifest, workspace_document)
    _WORKSPACE_CACHE.clear()
    _PACKAGE_NAME_CACHE.clear()
    print(f"created {root} ({'library' if is_lib else 'binary'} '{name}')")
    return 0


def load_lock_commits(root: Path) -> dict[str, str]:
    lock_path = lock_root(root) / LOCKFILE
    if not lock_path.exists():
        return {}
    document = load_lockfile(lock_path)
    commits: dict[str, str] = {}
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    for entry in packages:
        if isinstance(entry, dict) and "name" in entry and "commit" in entry:
            commits[str(entry["name"])] = str(entry["commit"])
    return commits


def package_output_dir(root: Path, profile: str, target: str | None) -> Path:
    workspace = workspace_root_for_package(root)
    if workspace is not None:
        directory = workspace / "build" / profile
        if target:
            safe = "".join(
                character if character.isalnum() or character in "-_." else "_"
                for character in target
            )
            directory = directory / safe
        return directory / package_name_for(root)
    directory = root / "build" / profile
    if target:
        safe = "".join(
            character if character.isalnum() or character in "-_." else "_"
            for character in target
        )
        directory = directory / safe
    return directory


def _dependency_search_roots(document: tomlkit.TOMLDocument, root: Path) -> list[Path]:
    roots: list[Path] = []
    dependencies = document.get("dependencies", {})
    patches = document.get("patch", {})
    if not isinstance(dependencies, dict):
        return roots
    if not isinstance(patches, dict):
        patches = {}
    for name, spec in dependencies.items():
        effective, _ = _effective_dependency(str(name), spec, patches)
        if not isinstance(effective, dict):
            continue
        if "path" in effective and "git" not in effective:
            candidate = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            candidate = vendor_root(root) / "vendor" / str(name)
            if effective.get("path"):
                candidate = candidate / str(effective["path"])
        else:
            continue
        if candidate.is_dir():
            roots.append(candidate)
    return roots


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


def _hash_dependency_tree(digest, manifest_path: Path, stack: tuple[Path, ...]) -> None:
    root = manifest_path.parent.resolve()
    if root in stack:
        return
    digest.update(str(root).encode())
    try:
        document = load_manifest(manifest_path)
    except (OSError, SystemExit):
        return
    digest.update(manifest_path.read_bytes())
    _hash_tree(digest, root / "src")
    dependencies = document.get("dependencies", {})
    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}
    if not isinstance(dependencies, dict):
        return
    for name, spec in sorted(dependencies.items()):
        effective, _ = _effective_dependency(str(name), spec, patches)
        if not isinstance(effective, dict):
            continue
        child = None
        if "path" in effective and "git" not in effective:
            child = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            candidate = vendor_root(root) / "vendor" / str(name)
            if effective.get("path"):
                candidate = candidate / str(effective["path"])
            if candidate.exists():
                child = candidate.resolve()
        if child is not None:
            _hash_dependency_tree(digest, child / MANIFEST, (*stack, root))


def artifact_cache_path(
    root: Path,
    profile: str,
    target: str | None,
    name: str,
    source: Path,
    flags: list[str],
    profile_config: dict | None = None,
) -> Path:
    digest = hashlib.sha256()
    digest.update((root / MANIFEST).read_bytes())
    lock = lock_root(root) / LOCKFILE
    if lock.exists():
        digest.update(lock.read_bytes())
    digest.update(source.read_bytes())
    digest.update(profile.encode())
    digest.update((target or "").encode())
    digest.update(name.encode())
    document = load_manifest(root / MANIFEST)
    _hash_dependency_tree(digest, root / MANIFEST, ())
    if profile_config:
        pgo_profile = profile_config.get("pgo-profile")
        if pgo_profile:
            path = Path(str(pgo_profile))
            if not path.is_absolute():
                path = root / path
            try:
                digest.update(path.read_bytes())
            except OSError:
                digest.update(str(path).encode())
    for dependency in _dependency_search_roots(document, root):
        _hash_tree(digest, package_output_dir(dependency, profile, target) / "cache")
    digest.update("\0".join(flags).encode())
    compiler_path = compiler()
    try:
        stat = Path(compiler_path).stat()
        digest.update(f"{stat.st_mtime_ns}:{stat.st_size}".encode())
    except OSError:
        digest.update(compiler_path.encode())
    base = Path(
        os.environ.get(
            "PLLVM_ARTIFACT_CACHE", Path.home() / ".cache" / "pllvm" / "artifacts"
        )
    )
    return base / digest.hexdigest()


def load_lock_entries(root: Path) -> dict[str, dict]:
    entries: dict[str, dict] = {}
    for entry in _lock_packages(root):
        if "name" not in entry:
            continue
        name = str(entry["name"])
        if name in entries and entries[name] != entry:
            raise SystemExit(
                f"pllvm: {LOCKFILE} contains conflicting entries for package '{name}'"
            )
        entries[name] = entry
    return entries


def ensure_lock(root: Path, document: tomlkit.TOMLDocument, offline: bool) -> None:
    lock_path = lock_root(root) / LOCKFILE
    if not lock_path.exists():
        write_lockfile(root, document, offline)
        return
    entries = load_lock_entries(root)
    for name, entry in entries.items():
        for dependency in entry.get("dependencies", []) or []:
            dependency_name = str(dependency)
            if dependency_name not in entries:
                raise SystemExit(
                    f"pllvm: {LOCKFILE} entry '{name}' depends on "
                    f"'{dependency_name}', which is missing from {LOCKFILE}; "
                    "run 'pllvm update'"
                )

    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}

    def compare(name: str, spec, actual: str, owner_root: Path) -> None:
        entry = entries.get(actual)
        if entry is None:
            raise SystemExit(
                f"pllvm: dependency '{name}' is missing from {LOCKFILE}; "
                "run 'pllvm update'"
            )
        if isinstance(spec, str):
            if str(entry.get("version", "")) != spec:
                raise SystemExit(
                    f"pllvm: dependency '{name}' no longer matches {LOCKFILE}; "
                    "run 'pllvm update'"
                )
            return
        if not isinstance(spec, dict):
            return
        if "path" in spec and "git" not in spec:
            requested = str(spec["path"])
            locked = str(entry.get("path", ""))
            if os.path.isabs(locked):
                requested = str((owner_root / requested).resolve())
            if str(entry.get("source", "")) != "path" or locked != requested:
                raise SystemExit(
                    f"pllvm: path dependency '{name}' no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'"
                )
            return
        if "git" in spec:
            if str(entry.get("source", "")) != "git" or str(
                entry.get("git", "")
            ) != str(spec["git"]):
                raise SystemExit(
                    f"pllvm: git dependency '{name}' no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'"
                )
            for key in ("rev", "tag", "branch"):
                if key in spec and str(entry.get(key, "")) != str(spec[key]):
                    raise SystemExit(
                        f"pllvm: dependency '{name}' {key} no longer matches "
                        f"{LOCKFILE}; run 'pllvm update'"
                    )
            if not entry.get("commit"):
                raise SystemExit(
                    f"pllvm: dependency '{name}' has no pinned commit in "
                    f"{LOCKFILE}; run 'pllvm update'"
                )
            if str(entry.get("path", "")) != str(spec.get("path", "")):
                raise SystemExit(
                    f"pllvm: dependency '{name}' path no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'"
                )

    def visit(
        owner_root: Path, owner_document: tomlkit.TOMLDocument, stack: tuple[Path, ...]
    ) -> None:
        dependencies = owner_document.get("dependencies", {})
        if not isinstance(dependencies, dict):
            return
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if isinstance(effective, str):
                compare(str(name), effective, actual, owner_root)
                continue
            if not isinstance(effective, dict):
                continue
            if "path" in effective and "git" not in effective:
                target = (owner_root / str(effective["path"])).resolve()
                if package_is_workspace_member(target):
                    continue
            compare(str(name), effective, actual, owner_root)
            entry = entries.get(actual)
            if entry is None:
                continue
            dependency_root = None
            if "path" in effective and "git" not in effective:
                dependency_root = (owner_root / str(effective["path"])).resolve()
            elif "git" in effective:
                candidate = vendor_root(owner_root) / "vendor" / str(name)
                if effective.get("path"):
                    candidate = candidate / str(effective["path"])
                if candidate.exists():
                    dependency_root = candidate.resolve()
            if dependency_root is None or not (dependency_root / MANIFEST).exists():
                continue
            if dependency_root in stack:
                raise SystemExit(f"pllvm: dependency cycle at '{dependency_root}'")
            visit(
                dependency_root,
                load_manifest(dependency_root / MANIFEST),
                (*stack, dependency_root),
            )

    visit(root, document, (root,))


def write_lockfile(
    root: Path,
    document: tomlkit.TOMLDocument,
    offline: bool,
    refresh: bool = False,
    update_name: str | None = None,
    patches: dict | None = None,
) -> None:
    workspace = workspace_root_for_package(root)
    if workspace is not None:
        root = workspace
        document = _workspace_lock_document(workspace)
        patches = None
    dependencies = document.get("dependencies", {})
    old_commits = load_lock_commits(root)
    if patches is None:
        patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}
    lock = tomlkit.document()
    packages = tomlkit.array()
    seen: dict[str, Path] = {}
    signatures: dict[str, tuple] = {}

    def signature(spec, owner_root: Path) -> tuple:
        if isinstance(spec, dict):
            if "path" in spec and "git" not in spec:
                return ("path", str((owner_root / str(spec["path"])).resolve()))
            if "git" in spec:
                return (
                    "git",
                    str(spec["git"]),
                    str(spec.get("rev", "")),
                    str(spec.get("tag", "")),
                    str(spec.get("branch", "")),
                    str(spec.get("path", "")),
                )
        return ("version", str(spec))

    def source_entry(name: str, spec, owner_root: Path) -> tuple[dict, Path | None]:
        entry = {
            "name": name,
            "source": "version",
            "dependencies": [],
        }
        package_root = None
        if isinstance(spec, dict) and "path" in spec and "git" not in spec:
            entry["source"] = "path"
            entry["path"] = str(spec["path"])
            package_root = (owner_root / str(spec["path"])).resolve()
        elif isinstance(spec, dict) and "git" in spec:
            entry["source"] = "git"
            entry["git"] = str(spec["git"])
            for key in ("rev", "tag", "branch"):
                if key in spec:
                    entry[key] = str(spec[key])
            if spec.get("path"):
                entry["path"] = str(spec["path"])
            refresh_this = refresh and (update_name is None or name == update_name)
            commit = None if refresh_this else old_commits.get(name)
            if commit is None:
                if offline:
                    raise SystemExit(
                        f"pllvm: no pinned commit for '{name}' in "
                        f"{LOCKFILE} and --offline is set"
                    )
                commit = git_revision(
                    str(spec["git"]),
                    spec.get("rev") or spec.get("tag") or spec.get("branch"),
                )
            entry["commit"] = commit
            package_root = vendor_root(owner_root) / "vendor" / name
            if spec.get("path"):
                package_root = package_root / str(spec["path"])
        else:
            entry["version"] = str(spec)
        return entry, package_root

    def manifest_dependencies(package_root: Path | None) -> tuple[dict, list[str]]:
        if package_root is None:
            return {}, []
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            return {}, []
        dependency_document = load_manifest(manifest_path)
        nested = dependency_document.get("dependencies", {})
        if not isinstance(nested, dict):
            nested = {}
        names = []
        for name, spec in nested.items():
            _, actual = _effective_dependency(str(name), spec, patches)
            names.append(actual)
        return nested, names

    def check_signature(actual: str, spec, owner_root: Path) -> None:
        current = signature(spec, owner_root)
        previous = signatures.get(actual)
        if previous is not None and previous != current:
            raise SystemExit(
                f"pllvm: package '{actual}' is required with different "
                "sources or revisions; align the revisions or use [patch]"
            )
        signatures[actual] = current

    def add_transitive(package_root: Path, dep_document, stack: tuple[Path, ...]):
        nested, _ = manifest_dependencies(package_root)
        for name, spec in nested.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if isinstance(effective, str):
                continue
            check_signature(actual, effective, package_root)
            if actual in seen:
                candidate = package_root
                if isinstance(effective, dict) and "git" in effective:
                    candidate = vendor_root(package_root) / "vendor" / actual
                if isinstance(effective, dict) and effective.get("path"):
                    candidate = candidate / str(effective["path"])
                candidate = candidate.resolve()
                if seen[actual] != candidate:
                    raise SystemExit(
                        f"pllvm: package '{actual}' resolves to both "
                        f"'{seen[actual]}' and '{candidate}'"
                    )
                continue
            entry, root_path = source_entry(actual, effective, package_root)
            entry["package"] = actual
            child_root = root_path
            _, child_names = manifest_dependencies(child_root)
            entry["dependencies"] = child_names
            packages.append(_to_toml(entry))
            if child_root is not None and child_root not in stack:
                seen[actual] = child_root
                child_manifest = child_root / MANIFEST
                if child_manifest.exists():
                    add_transitive(
                        child_root, load_manifest(child_manifest), (*stack, child_root)
                    )

    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            check_signature(actual, effective, root)
            entry, package_root = source_entry(actual, effective, root)
            _, names = manifest_dependencies(package_root)
            entry["dependencies"] = names
            packages.append(_to_toml(entry))
            if package_root is not None:
                seen[actual] = package_root
                manifest_path = package_root / MANIFEST
                if manifest_path.exists():
                    add_transitive(
                        package_root, load_manifest(manifest_path), (root, package_root)
                    )
    lock["version"] = 1
    lock["package"] = packages
    (root / LOCKFILE).write_text(tomlkit.dumps(lock))


def _to_toml(entry: dict):
    table = tomlkit.inline_table()
    for key, value in entry.items():
        table[key] = value
    return table


def git_revision(url: str, reference: str | None) -> str:
    ref = reference or "HEAD"
    candidates = [ref + "^{}"]
    if not ref.startswith("refs/"):
        candidates.append("refs/tags/" + ref + "^{}")
    candidates.append(ref)
    for candidate in candidates:
        try:
            result = subprocess.run(
                ["git", "ls-remote", url, candidate],
                capture_output=True,
                text=True,
                check=False,
            )
        except OSError as error:
            raise SystemExit(f"pllvm: cannot run git: {error}") from None
        if result.returncode == 0 and result.stdout.strip():
            return result.stdout.splitlines()[0].split()[0]
    raise SystemExit(f"pllvm: cannot resolve git revision '{ref}' of {url}")


def git_cache_path(url: str) -> Path:
    digest = hashlib.sha256(url.encode("utf-8")).hexdigest()
    base = Path(
        os.environ.get("PLLVM_GIT_CACHE", Path.home() / ".cache" / "pllvm" / "git")
    )
    return base / digest


def _run_git(arguments: list[str], description: str) -> subprocess.CompletedProcess:
    """Run git, converting process failures into a package-tool error."""
    try:
        result = subprocess.run(arguments, capture_output=True, text=True)
    except OSError as error:
        raise SystemExit(f"pllvm: cannot run git: {error}") from None
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        if detail:
            detail = ": " + detail.splitlines()[-1]
        raise SystemExit(f"pllvm: {description} failed{detail}")
    return result


def ensure_git_dependency(name: str, spec: dict, root: Path, offline: bool) -> Path:
    target = vendor_root(root) / "vendor" / name
    subdir = spec.get("path")
    package_root = target / str(subdir) if subdir else target
    commits = load_lock_commits(root)
    reference = (
        commits.get(name) or spec.get("rev") or spec.get("tag") or spec.get("branch")
    )
    if (target / ".git").is_dir():
        if reference:
            try:
                checkout = subprocess.run(
                    ["git", "-C", str(target), "checkout", str(reference)],
                    capture_output=True,
                    text=True,
                )
            except OSError as error:
                raise SystemExit(f"pllvm: cannot run git: {error}") from None
            if checkout.returncode != 0:
                if offline:
                    raise SystemExit(
                        f"pllvm: vendored dependency '{name}' is not at "
                        f"'{reference}' and --offline is set"
                    )
                _run_git(
                    ["git", "-C", str(target), "fetch", str(spec["git"])],
                    f"fetching dependency '{name}'",
                )
                _run_git(
                    ["git", "-C", str(target), "checkout", str(reference)],
                    f"checking out dependency '{name}'",
                )
        return package_root
    url = str(spec["git"])
    cache = git_cache_path(url)
    if not (cache / ".git").is_dir():
        if offline:
            raise SystemExit(
                f"pllvm: dependency '{name}' is not vendored or cached and "
                "--offline is set"
            )
        cache.parent.mkdir(parents=True, exist_ok=True)
        _run_git(
            ["git", "clone", url, str(cache)],
            f"cloning dependency '{name}' from {url}",
        )
    elif not offline:
        _run_git(
            ["git", "-C", str(cache), "fetch", "--all"],
            f"fetching dependency '{name}' from {url}",
        )
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists() or target.is_symlink():
        _remove_path(target)
    _run_git(
        ["git", "clone", str(cache), str(target)],
        f"checking out dependency '{name}'",
    )
    if reference:
        _run_git(
            ["git", "-C", str(target), "checkout", str(reference)],
            f"checking out dependency '{name}'",
        )
    return package_root


def fetch_dependency_graph(
    owner_root: Path,
    document: tomlkit.TOMLDocument,
    patches: dict,
    offline: bool,
    stack: tuple[Path, ...] | None = None,
) -> None:
    stack = stack or ()
    if owner_root in stack:
        return
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        return
    for name, spec in dependencies.items():
        effective, _ = _effective_dependency(str(name), spec, patches)
        if not isinstance(effective, dict):
            continue
        if "git" in effective:
            dependency_root = ensure_git_dependency(
                str(name), effective, owner_root, offline
            )
        elif "path" in effective:
            dependency_root = (owner_root / str(effective["path"])).resolve()
        else:
            continue
        manifest_path = dependency_root / MANIFEST
        if not manifest_path.exists():
            continue
        if dependency_root in stack:
            raise SystemExit(f"pllvm: dependency cycle at '{dependency_root}'")
        fetch_dependency_graph(
            dependency_root,
            load_manifest(manifest_path),
            patches,
            offline,
            (*stack, dependency_root),
        )


def validate_manifest(document: tomlkit.TOMLDocument, root: Path) -> None:
    package = document.get("package")
    if not isinstance(package, dict):
        raise SystemExit("pllvm: manifest is missing [package]")
    name = str(package.get("name", "")).strip()
    if not name:
        raise SystemExit("pllvm: [package].name must not be empty")
    if "/" in name or "\\" in name:
        raise SystemExit(f"pllvm: invalid package name '{name}'")
    dialect = package.get("dialect")
    if dialect is not None:
        try:
            int(str(dialect))
        except ValueError:
            raise SystemExit("pllvm: [package].dialect must be an integer") from None
    targets: set[str] = set()
    lib = document.get("lib")
    entries = []
    if lib is not None:
        if not isinstance(lib, dict):
            raise SystemExit("pllvm: [lib] must be a table")
        entries.append(lib)
    for table in ("bin", "test", "bench", "example"):
        entries_list = document.get(table, [])
        if isinstance(entries_list, dict):
            entries_list = [entries_list]
        if not isinstance(entries_list, list):
            raise SystemExit(f"pllvm: [[{table}]] must be an array of tables")
        entries.extend(entries_list)
    for entry in entries:
        if not isinstance(entry, dict):
            raise SystemExit("pllvm: target entries must be tables")
        target = str(entry.get("name", name))
        if target in targets:
            raise SystemExit(f"pllvm: duplicate target name '{target}'")
        targets.add(target)
        if "path" in entry and not str(entry["path"]).strip():
            raise SystemExit(f"pllvm: target '{target}' has an empty path")
        required = entry.get("required-features", [])
        if not isinstance(required, (str, list)):
            raise SystemExit(
                f"pllvm: target '{target}' required-features must be a list"
            )
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        raise SystemExit("pllvm: [dependencies] must be a table")
    for dep, spec in dependencies.items():
        if isinstance(spec, str):
            continue
        if not isinstance(spec, dict):
            raise SystemExit(f"pllvm: dependency '{dep}' must be a string or table")
        if not spec:
            raise SystemExit(f"pllvm: dependency '{dep}' is empty")
        if "path" in spec and "git" not in spec:
            if not str(spec.get("path", "")).strip():
                raise SystemExit(f"pllvm: dependency '{dep}' has an empty path")
            if any(key in spec for key in ("rev", "tag", "branch")):
                raise SystemExit(
                    f"pllvm: path dependency '{dep}' cannot pin a git revision"
                )
        if "git" in spec:
            references = [key for key in ("rev", "tag", "branch") if key in spec]
            if len(references) > 1:
                raise SystemExit(
                    f"pllvm: dependency '{dep}' specifies multiple references"
                )
            if not str(spec.get("git", "")).strip():
                raise SystemExit(f"pllvm: dependency '{dep}' has an empty git URL")
        if "optional" in spec and not isinstance(spec["optional"], bool):
            raise SystemExit(f"pllvm: dependency '{dep}' optional must be a boolean")
        if "default-features" in spec and not isinstance(
            spec["default-features"], bool
        ):
            raise SystemExit(
                f"pllvm: dependency '{dep}' default-features must be a boolean"
            )
        if "features" in spec and not isinstance(spec["features"], list):
            raise SystemExit(f"pllvm: dependency '{dep}' features must be a list")
    build_dependencies = document.get("build-dependencies", {})
    if not isinstance(build_dependencies, dict):
        raise SystemExit("pllvm: [build-dependencies] must be a table")
    for dep, spec in build_dependencies.items():
        if not isinstance(spec, dict):
            raise SystemExit(f"pllvm: build dependency '{dep}' must be a table")
        if spec.get("optional") is True:
            raise SystemExit(f"pllvm: build dependency '{dep}' cannot be optional")
    _feature_table(document)
    codegen = document.get("codegen", {})
    if isinstance(codegen, dict):
        for key in ("target-cpu", "tune-cpu"):
            if key in codegen and not isinstance(codegen[key], str):
                raise SystemExit(f"pllvm: [codegen].{key} must be a string")
        if "target-features" in codegen:
            features = codegen["target-features"]
            if not isinstance(features, (str, list)):
                raise SystemExit(
                    "pllvm: [codegen].target-features must be a string or list"
                )
        for key in ("default-nounwind", "default-noundef"):
            if key in codegen and not isinstance(codegen[key], bool):
                raise SystemExit(f"pllvm: [codegen].{key} must be a boolean")
        if "default-fast-math" in codegen:
            value = codegen["default-fast-math"]
            if not isinstance(value, (str, list)):
                raise SystemExit(
                    "pllvm: [codegen].default-fast-math must be a string or list"
                )
        modules = codegen.get("modules", {})
        if not isinstance(modules, dict):
            raise SystemExit("pllvm: [codegen.modules] must be a table")
        for module_name, table in modules.items():
            if not isinstance(table, dict):
                raise SystemExit(
                    f"pllvm: [codegen.modules.'{module_name}'] must be a table"
                )
            opt_level = table.get("opt-level")
            if opt_level is not None and str(opt_level) not in (
                "0",
                "1",
                "2",
                "3",
                "s",
                "z",
            ):
                raise SystemExit(
                    f"pllvm: [codegen.modules.'{module_name}'].opt-level "
                    "must be 0, 1, 2, 3, s, or z"
                )
            lto = table.get("lto")
            if (
                lto is not None
                and not isinstance(lto, bool)
                and str(lto)
                not in (
                    "false",
                    "none",
                    "off",
                    "full",
                    "thin",
                )
            ):
                raise SystemExit(
                    f"pllvm: [codegen.modules.'{module_name}'].lto "
                    "must be false, none, full, or thin"
                )
    c_config = document.get("c", {})
    if c_config is not None:
        if not isinstance(c_config, dict):
            raise SystemExit("pllvm: [c] must be a table")
        for key in ("include-dirs", "system-include-dirs", "defines"):
            value = c_config.get(key, [])
            if not isinstance(value, list):
                raise SystemExit(f"pllvm: [c].{key} must be an array")
        if "standard" in c_config and not isinstance(c_config["standard"], str):
            raise SystemExit("pllvm: [c].standard must be a string")
    build = document.get("build", {})
    if build is not None:
        if not isinstance(build, dict):
            raise SystemExit("pllvm: [build] must be a table")
        if "script" in build and not isinstance(build["script"], str):
            raise SystemExit("pllvm: [build].script must be a string")
        for key in ("libs", "link-search", "link-args", "sources"):
            value = build.get(key, [])
            if isinstance(value, str):
                continue
            if not isinstance(value, list):
                raise SystemExit(f"pllvm: [build].{key} must be an array")
    export = document.get("export", {})
    if export is not None:
        if not isinstance(export, dict):
            raise SystemExit("pllvm: [export] must be a table")
        for key in ("files", "directories"):
            value = export.get(key, [])
            if isinstance(value, str):
                continue
            if not isinstance(value, list):
                raise SystemExit(f"pllvm: [export].{key} must be an array")
    profile = document.get("profile", {})
    if profile and not isinstance(profile, dict):
        raise SystemExit("pllvm: [profile] must be a table")
    if isinstance(profile, dict):
        for profile_name, table in profile.items():
            if not isinstance(table, dict):
                raise SystemExit(f"pllvm: profile '{profile_name}' must be a table")
            debug = table.get("debug")
            if debug is not None and not isinstance(debug, (bool, str)):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug must be a boolean or string"
                )
            if isinstance(debug, str) and debug not in (
                "full",
                "line-tables",
                "line-tables-only",
            ):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug value '{debug}' "
                    "is not supported"
                )
            for key in ("debug-assertions", "debug_assertions"):
                debug_assertions = table.get(key)
                if debug_assertions is not None and not isinstance(
                    debug_assertions, bool
                ):
                    raise SystemExit(
                        f"pllvm: [profile.{profile_name}].{key} must be a boolean"
                    )
            split = table.get("split-debuginfo")
            if split is not None and str(split) not in ("off", "packed", "unpacked"):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].split-debuginfo must be "
                    "off, packed, or unpacked"
                )
            info_format = table.get("debug-info-format")
            if info_format is not None and str(info_format) not in (
                "dwarf",
                "codeview",
            ):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug-info-format must "
                    "be dwarf or codeview"
                )


def _dependency_root(owner_root: Path, name: str, spec: dict, offline: bool) -> Path:
    if "git" in spec:
        return ensure_git_dependency(name, spec, owner_root, offline)
    if "path" in spec:
        requested = (owner_root / str(spec["path"])).resolve()
        vendored = (vendor_root(owner_root) / "vendor" / name).resolve()
        if not requested.exists() and vendored.exists():
            return vendored
        return requested
    raise SystemExit(f"pllvm: dependency '{name}' is not a path or git source")


def _effective_dependency(name: str, spec, patches: dict) -> tuple[object, str]:
    if not isinstance(spec, dict):
        patch = patches.get(name)
        return (patch if patch is not None else spec), name
    actual = str(spec.get("package", name))
    patch = patches.get(name)
    if patch is None:
        patch = patches.get(actual)
    if patch is not None:
        return patch, actual
    return spec, actual


def _lock_packages(root: Path) -> list[dict]:
    lock_path = lock_root(root) / LOCKFILE
    if not lock_path.exists():
        return []
    document = load_lockfile(lock_path)
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    if not isinstance(packages, list):
        return []
    return [dict(entry) for entry in packages if isinstance(entry, dict)]


def prepare_dependency_api(
    package_root: Path, profile: str, target: str | None
) -> Path | None:
    manifest_path = package_root / MANIFEST
    if not manifest_path.exists():
        return None
    document = load_manifest(manifest_path)
    api_dir = package_output_dir(package_root, profile, target) / "api"
    lib = document.get("lib")
    if not isinstance(lib, dict):
        shutil.rmtree(api_dir, ignore_errors=True)
        return None
    name = str(
        lib.get("name", document.get("package", {}).get("name", package_root.name))
    )
    interface = (
        package_output_dir(package_root, profile, target) / "cache" / f"{name}.plli"
    )
    if not interface.exists():
        shutil.rmtree(api_dir, ignore_errors=True)
        return None
    source_dir = api_dir / "src"
    source_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(interface, source_dir / "lib.plli")
    module_name = str(document.get("package", {}).get("name", package_root.name))
    if "." not in module_name:
        shutil.copy2(interface, source_dir / f"{module_name}.plli")
    prebuilt = package_output_dir(package_root, profile, target) / "cache" / "prebuilt"
    if prebuilt.is_dir():
        for module_interface in sorted(prebuilt.rglob("*.plli")):
            destination = source_dir / module_interface.relative_to(prebuilt)
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(module_interface, destination)
    return api_dir


def dependency_library_objects(
    root: Path,
    profile: str,
    target: str | None,
    patches: dict,
    stack: tuple[Path, ...] | None = None,
    enabled: dict[Path, set[str]] | None = None,
) -> list[str]:
    stack = stack or ()
    if root in stack:
        return []
    stack = (*stack, root)
    manifest_path = root / MANIFEST
    if not manifest_path.exists():
        return []
    document = load_manifest(manifest_path)
    objects: list[str] = []
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        return objects
    allowed = enabled.get(root.resolve()) if enabled else None
    for name, spec in dependencies.items():
        if allowed is not None and str(name) not in allowed:
            continue
        effective, _ = _effective_dependency(str(name), spec, patches)
        if not isinstance(effective, dict):
            continue
        if "path" in effective and "git" not in effective:
            dependency_root = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            dependency_root = vendor_root(root) / "vendor" / str(name)
            if effective.get("path"):
                dependency_root = dependency_root / str(effective["path"])
        else:
            continue
        if not dependency_root.exists():
            continue
        objects.extend(
            dependency_library_objects(
                dependency_root, profile, target, patches, stack, enabled
            )
        )
        dependency_document = load_manifest(dependency_root / MANIFEST)
        libraries = collect_targets(
            dependency_document, dependency_root, kinds=("lib",)
        )
        if libraries:
            library = libraries[0]
            output = package_output_dir(dependency_root, profile, target) / library.name
            if output.exists():
                objects.append(str(output))
            prebuilt = (
                package_output_dir(dependency_root, profile, target)
                / "cache"
                / "prebuilt"
            )
            if prebuilt.is_dir():
                for module_object in sorted(prebuilt.rglob("*.o")):
                    objects.append(str(module_object))
    return objects


def dependency_flags(
    document: tomlkit.TOMLDocument,
    root: Path,
    profile: str,
    target: str | None = None,
    offline: bool = False,
    patches: dict | None = None,
    enabled: dict[Path, set[str]] | None = None,
) -> list[str]:
    flags: list[str] = []
    root_patches = patches if patches is not None else document.get("patch", {})
    if not isinstance(root_patches, dict):
        root_patches = {}
    seen: dict[str, Path] = {}

    def add_package(package_root: Path, actual: str) -> None:
        previous = seen.get(actual)
        if previous is not None:
            if previous != package_root:
                raise SystemExit(
                    f"pllvm: package '{actual}' resolves to both "
                    f"'{previous}' and '{package_root}'"
                )
            return
        seen[actual] = package_root
        api_dir = package_output_dir(package_root, profile, target) / "api"
        package_dir = api_dir if (api_dir / "src").is_dir() else package_root
        flags.extend(["--package", f"{actual}={package_dir}"])
        source = package_dir / "src"
        if source.is_dir():
            flags.extend(["--module-root", f"{actual}={source}"])
            flags.extend(["-I", str(source)])
        include = package_output_dir(package_root, profile, target) / "include"
        if include.is_dir():
            flags.extend(["-I", str(include)])

    def visit(
        owner_root: Path,
        owner_document: tomlkit.TOMLDocument,
        patches: dict,
        stack: tuple[Path, ...],
    ) -> None:
        dependencies = owner_document.get("dependencies", {})
        if not isinstance(dependencies, dict):
            return
        allowed = enabled.get(owner_root.resolve()) if enabled else None
        for name, spec in dependencies.items():
            if allowed is not None and str(name) not in allowed:
                continue
            effective, actual = _effective_dependency(str(name), spec, patches)
            if isinstance(effective, str):
                continue
            if not isinstance(effective, dict):
                raise SystemExit(
                    f"pllvm: dependency '{name}' must be a string or table"
                )
            package_root = _dependency_root(owner_root, str(name), effective, offline)
            if package_root in stack:
                raise SystemExit(f"pllvm: dependency cycle at '{package_root}'")
            manifest_path = package_root / MANIFEST
            if not manifest_path.exists():
                raise SystemExit(
                    f"pllvm: dependency '{name}' has no {MANIFEST} in '{package_root}'"
                )
            dependency_document = load_manifest(manifest_path)
            dependency_name = str(
                dependency_document.get("package", {}).get("name", package_root.name)
            )
            if dependency_name != actual:
                raise SystemExit(
                    f"pllvm: dependency '{name}' names package "
                    f"'{dependency_name}' but the manifest expects '{actual}'"
                )
            add_package(package_root, actual)
            visit(package_root, dependency_document, patches, (*stack, package_root))

    visit(root, document, root_patches, (root,))
    return flags


def _merge_profile_tables(base: dict, override: dict) -> dict:
    result = dict(base)
    for key, value in override.items():
        if (
            key == "package"
            and isinstance(value, dict)
            and isinstance(result.get(key), dict)
        ):
            packages = dict(result[key])
            packages.update(value)
            result[key] = packages
        else:
            result[key] = value
    return result


def resolve_profile(
    document: tomlkit.TOMLDocument,
    name: str,
    package_name: str | None = None,
    workspace_document=None,
) -> dict:
    table: dict = {}
    if workspace_document is not None:
        workspace_profiles = workspace_document.get("profile", {})
        if isinstance(workspace_profiles, dict):
            for profile, raw in workspace_profiles.items():
                if isinstance(raw, dict):
                    table[str(profile)] = dict(raw)
    own_profiles = document.get("profile", {})
    if isinstance(own_profiles, dict):
        for profile, raw in own_profiles.items():
            if isinstance(raw, dict):
                table[str(profile)] = _merge_profile_tables(
                    table.get(str(profile), {}), raw
                )
    builtins = {
        "dev": {"opt-level": 0, "debug": False, "debug-assertions": True},
        "release": {"opt-level": 2, "debug": False, "debug-assertions": False},
        "bench": {"opt-level": 3, "debug": False, "debug-assertions": False},
    }
    active: set[str] = set()

    def resolve(profile: str) -> dict:
        if profile in active:
            raise SystemExit(f"pllvm: profile inheritance cycle at '{profile}'")
        active.add(profile)
        result = dict(builtins.get(profile, {}))
        raw = table.get(profile, {})
        if not isinstance(raw, dict):
            raise SystemExit(f"pllvm: profile '{profile}' must be a table")
        parent = raw.get("inherits")
        if parent is None and profile not in builtins:
            parent = "dev"
        if parent is not None:
            result.update(resolve(str(parent)))
        for key, value in raw.items():
            if key not in ("inherits", "package"):
                result[key] = value
        overrides = raw.get("package", {})
        if package_name and isinstance(overrides, dict):
            override = overrides.get(package_name)
            if isinstance(override, dict):
                for key, value in override.items():
                    if key != "inherits":
                        result[key] = value
        active.remove(profile)
        return result

    return resolve(name)


class BuildContext:
    def __init__(
        self,
        root: Path,
        package: str,
        profile: str,
        target: str | None,
        out_dir: Path,
        cfgs: list[str],
        env: dict[str, str],
        flags: list[str],
    ):
        self.api_version = 1
        self.package = package
        self.profile = profile
        self.target = target or ""
        self.out_dir = out_dir
        self.cfgs = cfgs
        self.env = env
        self.extra_objects: list[str] = []
        self.extra_libs: list[str] = []
        self.link_search_paths: list[str] = []
        self.rerun_paths: list[str] = []
        self.rerun_env: list[str] = []
        self.build_dependencies: dict[str, str] = {}
        self.default_called = False
        self._root = root
        self._flags = flags
        self.targets: list[dict] = []
        self.built: dict[str, str] = {}
        self.headers: dict[str, str] = {}
        self.interfaces: dict[str, str] = {}

    def run(
        self,
        command: list[str],
        cwd: str | None = None,
        env: dict[str, str] | None = None,
        check: bool = True,
    ) -> int:
        merged_env = self.env
        if env:
            merged_env = dict(self.env)
            merged_env.update(env)
        directory = self._root if cwd is None else self._root / cwd
        result = subprocess.run(
            [str(item) for item in command], cwd=directory, env=merged_env
        )
        if check and result.returncode != 0:
            raise SystemExit(result.returncode)
        return result.returncode

    def compile(
        self,
        source: str,
        module: str | None = None,
        out: str | None = None,
        flags: list[str] | None = None,
    ) -> Path:
        source_path = self._root / source
        stem = source_path.stem
        module_name = module or stem
        if "." not in module_name:
            module_name = f"{self.package}.{module_name}"
        destination = Path(out) if out else self.out_dir / f"{stem}.o"
        if not destination.is_absolute():
            destination = self._root / destination
        destination.parent.mkdir(parents=True, exist_ok=True)
        command = [
            compiler(),
            str(source_path),
            "--module-path",
            module_name,
            "--emit-obj",
            "-o",
            str(destination),
            *self._flags,
        ]
        if flags:
            command.extend(flags)
        for cfg in self.cfgs:
            command.extend(["--cfg", cfg])
        self.run(command)
        self.extra_objects.append(str(destination))
        return destination

    def link(
        self,
        name: str,
        objects: list[str] | None = None,
        libs: list[str] | None = None,
        flags: list[str] | None = None,
    ) -> Path:
        destination = host_executable(self.out_dir / name)
        inputs = list(objects or [])
        for item in inputs:
            path = Path(item)
            if not path.is_absolute():
                inputs[inputs.index(item)] = str(self._root / path)
        command = ["clang", *inputs, "-o", str(destination)]
        for library in libs or []:
            command.append(f"-l{library}")
        if flags:
            command.extend(flags)
        self.run(command)
        return destination

    def link_search(self, path: str) -> None:
        self.link_search_paths.append(path)

    def rerun_if_changed(self, path: str) -> None:
        self.rerun_paths.append(path)

    def rerun_if_env_changed(self, name: str) -> None:
        self.rerun_env.append(name)

    def default_build(self) -> None:
        self.default_called = True


def resolve_build_python(selected: str | None) -> str:
    candidate = selected
    if not candidate:
        candidate = shutil.which("python3") or sys.executable
    elif os.sep in candidate:
        candidate = str(Path(candidate))
    else:
        found = shutil.which(candidate)
        if not found:
            raise SystemExit(f"pllvm: Python interpreter '{selected}' was not found")
        candidate = found
    try:
        probe = subprocess.run(
            [
                candidate,
                "-c",
                "import sys; raise SystemExit(0 if sys.version_info >= (3, 11) else 1)",
            ],
            capture_output=True,
        )
    except OSError:
        raise SystemExit(
            f"pllvm: Python interpreter '{candidate}' was not found"
        ) from None
    if probe.returncode != 0:
        raise SystemExit(f"pllvm: '{candidate}' is not Python 3.11 or newer")
    return candidate


def _hash_file(path: Path) -> str:
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return "<missing>"


def _hash_path(path: Path) -> str:
    if path.is_dir():
        digest = hashlib.sha256()
        _hash_tree(digest, path)
        return digest.hexdigest()
    return _hash_file(path)


def _default_build_inputs(root: Path) -> list[Path]:
    inputs: list[Path] = []
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        relative = path.relative_to(root)
        if relative.parts and relative.parts[0] in ("build", "vendor", ".git"):
            continue
        inputs.append(path)
    return inputs


def _build_script_cache_path(output_dir: Path) -> Path:
    return output_dir / "build-script.json"


def load_build_script_cache(script: Path, root: Path, output_dir: Path) -> dict | None:
    path = _build_script_cache_path(output_dir)
    if not path.exists():
        return None
    try:
        data = json.loads(path.read_text())
    except (OSError, ValueError):
        return None
    if str(data.get("script")) != str(script):
        return None
    for item in data.get("inputs", []):
        candidate = Path(str(item["path"]))
        if _hash_path(candidate) != item.get("hash"):
            return None
    for item in data.get("env", []):
        if os.environ.get(str(item["name"]), "<unset>") != item.get("value"):
            return None
    result = data.get("result", {})
    for object_path in result.get("extra_objects", []):
        if not Path(str(object_path)).exists():
            return None
    return result


def save_build_script_cache(
    script: Path, root: Path, output_dir: Path, context: BuildContext, result: dict
) -> None:
    tracked = (
        list(context.rerun_paths)
        if context.rerun_paths
        else [str(path) for path in _default_build_inputs(root)]
    )
    seen: set[str] = set()
    inputs = []
    for item in [str(root / MANIFEST), str(root / LOCKFILE), str(script), *tracked]:
        path = Path(item)
        if not path.is_absolute():
            path = root / path
        key = str(path)
        if key in seen:
            continue
        seen.add(key)
        inputs.append({"path": key, "hash": _hash_path(path)})
    environment = [
        {"name": name, "value": os.environ.get(name, "<unset>")}
        for name in context.rerun_env
    ]
    _build_script_cache_path(output_dir).write_text(
        json.dumps(
            {
                "script": str(script),
                "inputs": inputs,
                "env": environment,
                "result": result,
            },
            indent=2,
        )
    )


def apply_build_script_result(context: BuildContext, data: dict) -> None:
    context.cfgs[:] = [str(item) for item in data["cfgs"]]
    context.extra_objects.extend(str(item) for item in data["extra_objects"])
    context.extra_libs.extend(str(item) for item in data["extra_libs"])
    context.link_search_paths.extend(
        str(item) for item in data.get("link_search_paths", [])
    )
    context.rerun_paths.extend(str(item) for item in data.get("rerun_paths", []))
    context.rerun_env.extend(str(item) for item in data.get("rerun_env", []))
    context.default_called = bool(data["default_called"])
    context.built = {
        str(key): str(value) for key, value in data.get("built", {}).items()
    }
    context.headers = {
        str(key): str(value) for key, value in data.get("headers", {}).items()
    }
    context.interfaces = {
        str(key): str(value) for key, value in data.get("interfaces", {}).items()
    }
    context.build_dependencies = {
        str(key): str(value)
        for key, value in data.get("build_dependencies", {}).items()
    }


def run_build_script(
    script: Path, context: BuildContext, python: str | None = None
) -> None:
    interpreter = resolve_build_python(python)
    driver = Path(__file__).with_name("build_driver.py")
    with tempfile.TemporaryDirectory(prefix="pllvm-build-") as directory:
        context_path = Path(directory) / "context.json"
        result_path = Path(directory) / "result.json"
        context_path.write_text(
            json.dumps(
                {
                    "root": str(context._root),
                    "package": context.package,
                    "profile": context.profile,
                    "target": context.target,
                    "out_dir": str(context.out_dir),
                    "cfgs": context.cfgs,
                    "env": context.env,
                    "flags": context._flags,
                    "compiler": compiler(),
                    "targets": context.targets,
                    "build_dependencies": context.build_dependencies,
                }
            )
        )
        result = subprocess.run(
            [
                interpreter,
                str(driver),
                str(script),
                str(context_path),
                str(result_path),
            ],
            cwd=context._root,
            env=context.env,
        )
        if result.returncode != 0:
            raise SystemExit(result.returncode)
        data = json.loads(result_path.read_text())
    apply_build_script_result(context, data)


class BuildState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.built: set[Path] = set()
        self.building: dict[Path, threading.Event] = {}
        self.failed: dict[Path, BaseException] = {}
        self.packages: dict[str, Path] = {}
        self.feature_plans: dict[Path, FeatureSelection] | None = None
        self.slots: threading.BoundedSemaphore | None = None

    def limiter(self, jobs: int) -> threading.BoundedSemaphore:
        with self.lock:
            if self.slots is None:
                self.slots = threading.BoundedSemaphore(max(1, int(jobs)))
            return self.slots


class FeatureSelection:
    def __init__(self) -> None:
        self.active: set[str] = set()
        self.dep_features: dict[str, set[str]] = {}
        self.enabled_dependencies: set[str] = set()


def _feature_table(document) -> dict[str, list[str]]:
    table = document.get("features", {})
    if not isinstance(table, dict):
        raise SystemExit("pllvm: [features] must be a table")
    result: dict[str, list[str]] = {}
    for name, entries in table.items():
        if not isinstance(entries, list) or any(
            not isinstance(entry, str) for entry in entries
        ):
            raise SystemExit(f"pllvm: feature '{name}' must be an array of strings")
        result[str(name)] = [str(entry) for entry in entries]
    return result


def _optional_dependencies(document) -> dict[str, dict]:
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        return {}
    optional: dict[str, dict] = {}
    for name, spec in dependencies.items():
        if isinstance(spec, dict) and spec.get("optional") is True:
            optional[str(name)] = spec
    return optional


def _implicit_features(
    declared: dict[str, list[str]], optional: dict[str, dict]
) -> set[str]:
    explicit = set()
    for entries in declared.values():
        for entry in entries:
            if entry.startswith("dep:"):
                explicit.add(entry[4:])
    return {name for name in optional if name not in explicit and name not in declared}


def _split_feature_list(values) -> list[str]:
    if values is None:
        return []
    if isinstance(values, str):
        values = [values]
    result: list[str] = []
    for value in values:
        for part in str(value).replace(",", " ").split():
            if part:
                result.append(part)
    return result


def resolve_features(
    document,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
) -> FeatureSelection:
    declared = _feature_table(document)
    optional = _optional_dependencies(document)
    implicit = _implicit_features(declared, optional)
    available = set(declared) | implicit
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        dependencies = {}
    selection = FeatureSelection()
    selection.enabled_dependencies = {
        name
        for name, spec in dependencies.items()
        if not (isinstance(spec, dict) and spec.get("optional") is True)
    }

    queue: list[str] = []
    deferred_weak: list[str] = []

    def enable_dependency(name: str) -> None:
        if name not in optional and name not in dependencies:
            raise SystemExit(f"pllvm: feature refers to unknown dependency '{name}'")
        selection.enabled_dependencies.add(name)

    def activate(feature: str) -> None:
        if feature in selection.active:
            return
        if feature not in available:
            raise SystemExit(f"pllvm: unknown feature '{feature}'")
        selection.active.add(feature)
        if feature in implicit:
            selection.enabled_dependencies.add(feature)
        queue.extend(declared.get(feature, []))

    def request(token: str) -> None:
        if token.startswith("dep:"):
            enable_dependency(token[4:])
            return
        if "/" in token:
            dependency, feature = token.split("/", 1)
            weak = dependency.endswith("?")
            if weak:
                dependency = dependency[:-1]
            if dependency not in dependencies:
                raise SystemExit(
                    f"pllvm: feature '{token}' refers to unknown dependency "
                    f"'{dependency}'"
                )
            if weak and dependency not in selection.enabled_dependencies:
                # The dependency may still be enabled by a feature that has
                # not been processed yet, so retry after the queue drains.
                deferred_weak.append(token)
                return
            enable_dependency(dependency)
            if feature:
                selection.dep_features.setdefault(dependency, set()).add(feature)
            return
        activate(token)

    def drain_queue() -> None:
        while queue:
            request(queue.pop(0))

    if all_features:
        for feature in sorted(available):
            queue.append(feature)
    elif not no_default_features and "default" in declared:
        queue.append("default")
    for token in _split_feature_list(requested):
        request(token)
    drain_queue()
    while deferred_weak:
        before = (set(selection.active), set(selection.enabled_dependencies))
        pending, deferred_weak[:] = list(deferred_weak), []
        for token in pending:
            request(token)
        drain_queue()
        if (
            set(selection.active),
            set(selection.enabled_dependencies),
        ) == before and deferred_weak:
            break
    for name in available:
        if name in selection.active and name in implicit:
            selection.enabled_dependencies.add(name)
    return selection


def dependency_feature_requests(
    spec, selection: FeatureSelection, name: str
) -> tuple[list[str], bool]:
    requested = set(selection.dep_features.get(name, set()))
    configured = spec.get("features", []) if isinstance(spec, dict) else []
    requested.update(_split_feature_list(configured))
    defaults = True
    if isinstance(spec, dict):
        defaults = bool(spec.get("default-features", True))
    return sorted(requested), defaults


def _plan_feature_requests(
    requests: dict[Path, dict], patches: dict, offline: bool
) -> dict[Path, FeatureSelection]:
    plans: dict[Path, FeatureSelection] = {}
    queue = list(requests)
    while queue:
        package_root = queue.pop(0)
        request = requests[package_root]
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            raise SystemExit(f"pllvm: package '{package_root}' has no {MANIFEST}")
        package_document = load_manifest(manifest_path)
        selection = resolve_features(
            package_document,
            sorted(request["features"]),
            request["all"],
            not request["defaults"],
        )
        plans[package_root] = selection
        tables = []
        for table in ("dependencies", "build-dependencies"):
            entries = package_document.get(table, {})
            if isinstance(entries, dict):
                tables.append(entries)
        for entries in tables:
            for name, spec in entries.items():
                effective, _ = _effective_dependency(str(name), spec, patches)
                if not isinstance(effective, dict):
                    continue
                if effective.get("optional") is True and (
                    str(name) not in selection.enabled_dependencies
                ):
                    continue
                dependency_root = _dependency_root(
                    package_root, str(name), effective, offline
                ).resolve()
                features, defaults = dependency_feature_requests(
                    effective, selection, str(name)
                )
                entry = requests.get(dependency_root)
                if entry is None:
                    entry = {"features": set(), "all": False, "defaults": False}
                    requests[dependency_root] = entry
                added = False
                for feature in features:
                    if feature not in entry["features"]:
                        entry["features"].add(feature)
                        added = True
                if defaults and not entry["defaults"]:
                    entry["defaults"] = True
                    added = True
                if added and dependency_root not in queue:
                    queue.append(dependency_root)
    return plans


def plan_feature_graph(
    root: Path,
    document,
    patches: dict,
    offline: bool,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
) -> dict[Path, FeatureSelection]:
    """Resolve features for the whole graph, unioning requests per package."""
    requests: dict[Path, dict] = {
        root.resolve(): {
            "features": set(_split_feature_list(requested)),
            "all": all_features,
            "defaults": not no_default_features,
        }
    }
    return _plan_feature_requests(requests, patches, offline)


def plan_workspace_features(
    members: list[Path],
    patches: dict,
    offline: bool,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
) -> dict[Path, FeatureSelection]:
    requests: dict[Path, dict] = {}
    for member in members:
        requests[member.resolve()] = {
            "features": set(_split_feature_list(requested)),
            "all": all_features,
            "defaults": not no_default_features,
        }
    return _plan_feature_requests(requests, patches, offline)


def _feature_cfgs(selection: FeatureSelection) -> list[str]:
    return [f"feature={name}" for name in sorted(selection.active)]


def _profile_cfg_flags(profile: str, profile_config: dict) -> list[str]:
    """Return the cfgs implied by the active profile and its cfg table."""
    profile_cfgs = profile_config.get("cfg", {})
    if not isinstance(profile_cfgs, dict):
        profile_cfgs = {}
    debug_assertions = profile_config.get(
        "debug-assertions", profile_config.get("debug_assertions", False)
    )
    for key in ("debug-assertions", "debug_assertions"):
        if key in profile_cfgs:
            debug_assertions = profile_cfgs[key]
    if not isinstance(debug_assertions, bool):
        debug_assertions = str(debug_assertions).lower() in ("true", "1", "yes", "on")
    flags = [f"profile={profile}"]
    if debug_assertions:
        flags.append("debug_assertions")
    for key, value in profile_cfgs.items():
        if key in ("profile", "debug-assertions", "debug_assertions"):
            continue
        if isinstance(value, bool):
            value = "true" if value else "false"
        flags.append(f"{key}={value}")
    return flags


TARGET_KINDS = ("lib", "bin", "test", "bench", "example")
TARGET_TABLE = {
    "bin": "bin",
    "test": "test",
    "bench": "bench",
    "example": "example",
}
DEFAULT_TARGET_DIR = {
    "bin": "src/bin",
    "test": "tests",
    "bench": "benches",
    "example": "examples",
}


class Target:
    __slots__ = ("kind", "name", "required_features", "source")

    def __init__(
        self,
        name: str,
        kind: str,
        source: Path,
        required_features: tuple[str, ...] = (),
    ) -> None:
        self.name = name
        self.kind = kind
        self.source = source
        self.required_features = required_features

    @property
    def is_library(self) -> bool:
        return self.kind == "lib"

    def __repr__(self) -> str:
        return f"Target({self.kind}:{self.name})"


def _target_entries(document, table: str) -> list[dict]:
    entries = document.get(table, [])
    if isinstance(entries, dict):
        entries = [entries]
    if not isinstance(entries, list):
        raise SystemExit(f"pllvm: [[{table}]] must be an array of tables")
    return [entry for entry in entries if isinstance(entry, dict)]


def _default_target_path(root: Path, kind: str, name: str) -> Path | None:
    if kind == "lib":
        candidate = root / "src" / "lib.pll"
        return candidate if candidate.exists() else None
    directory = DEFAULT_TARGET_DIR[kind]
    candidate = root / directory / f"{name}.pll"
    if candidate.exists():
        return candidate
    candidate = root / directory / name / "main.pll"
    if candidate.exists():
        return candidate
    return None


def _discover_targets(root: Path, kind: str, package_name: str) -> list[Target]:
    targets: list[Target] = []
    if kind == "bin":
        main = root / "src" / "main.pll"
        if main.exists():
            targets.append(Target(package_name, "bin", main))
        binary_dir = root / "src" / "bin"
        if binary_dir.is_dir():
            for source in sorted(binary_dir.glob("*.pll")):
                targets.append(Target(source.stem, "bin", source))
        return targets
    directory = root / DEFAULT_TARGET_DIR[kind]
    if not directory.is_dir():
        return targets
    for source in sorted(directory.glob("*.pll")):
        targets.append(Target(source.stem, kind, source))
    for entry in sorted(directory.iterdir()):
        if not entry.is_dir():
            continue
        main = entry / "main.pll"
        if main.exists():
            targets.append(Target(entry.name, kind, main))
    return targets


def collect_targets(
    document,
    root: Path,
    include_auto: bool = True,
    kinds: tuple[str, ...] = TARGET_KINDS,
) -> list[Target]:
    """Return the manifest's targets, including auto-discovered ones."""
    package = document.get("package", {})
    package_name = str(package.get("name", root.name))
    targets: list[Target] = []
    if "lib" in kinds:
        lib = document.get("lib")
        if isinstance(lib, dict):
            name = str(lib.get("name", package_name))
            path = lib.get("path")
            source = (
                (root / str(path))
                if path
                else _default_target_path(root, "lib", package_name)
            )
            if source is not None:
                if not source.is_file():
                    raise SystemExit(
                        f"pllvm: lib target '{name}' source '{path}' does not exist"
                    )
                targets.append(Target(name, "lib", source))
        elif include_auto:
            source = root / "src" / "lib.pll"
            if source.exists():
                targets.append(Target(package_name, "lib", source))
    for kind in kinds:
        table = TARGET_TABLE.get(kind)
        if table is None:
            continue
        entries = _target_entries(document, table)
        explicit_sources: set[Path] = set()
        explicit_names: set[str] = set()
        for entry in entries:
            path = entry.get("path")
            name = entry.get("name")
            if name is None:
                name = Path(str(path)).stem if path else package_name
            name = str(name)
            source = (
                (root / str(path)) if path else _default_target_path(root, kind, name)
            )
            if source is None:
                raise SystemExit(f"pllvm: {kind} target '{name}' has no source file")
            if not source.is_file():
                raise SystemExit(
                    f"pllvm: {kind} target '{name}' source '{path}' does not exist"
                )
            required = entry.get("required-features", [])
            if isinstance(required, str):
                required = [required]
            if not isinstance(required, list):
                raise SystemExit(
                    f"pllvm: target '{name}' required-features must be a list"
                )
            explicit_sources.add(source.resolve())
            explicit_names.add(name)
            targets.append(
                Target(name, kind, source, tuple(str(item) for item in required))
            )
        if include_auto:
            for target in _discover_targets(root, kind, package_name):
                if target.source.resolve() in explicit_sources:
                    continue
                if target.name in explicit_names:
                    continue
                targets.append(target)
    seen: dict[str, Target] = {}
    for target in targets:
        key = f"{target.kind}:{target.name}"
        if key in seen:
            raise SystemExit(
                f"pllvm: duplicate {target.kind} target name '{target.name}'"
            )
        seen[key] = target
    return targets


def _kind_enabled(args, document, kind: str) -> bool:
    if kind == "lib":
        if getattr(args, "lib", False) or getattr(args, "all_targets", False):
            return True
        if (
            getattr(args, "tests", False)
            or getattr(args, "benches", False)
            or getattr(args, "examples", False)
        ):
            return True
        if getattr(args, "bin", None) or getattr(args, "bins", False):
            # Binaries link the package library, so build it with them.
            return True
        return getattr(args, "command", "") in ("build", "check", "run")
    if kind == "bin":
        if getattr(args, "bin", None) or getattr(args, "bins", False):
            return True
        if getattr(args, "all_targets", False):
            return True
        if (
            getattr(args, "test_name", None)
            or getattr(args, "bench_name", None)
            or getattr(args, "example", None)
        ):
            return False
        if getattr(args, "command", "") in ("build", "check", "run"):
            return not (
                getattr(args, "tests", False)
                or getattr(args, "benches", False)
                or getattr(args, "examples", False)
            )
        return False
    flag = {"test": "tests", "bench": "benches", "example": "examples"}[kind]
    named = {"test": "test_name", "bench": "bench_name", "example": "example"}[kind]
    return bool(
        getattr(args, flag, False)
        or getattr(args, named, None)
        or getattr(args, "all_targets", False)
    )


def select_targets(args, document, root: Path) -> list[Target]:
    command = getattr(args, "command", "")
    all_targets = collect_targets(document, root)
    if command in ("test", "bench"):
        kind = "test" if command == "test" else "bench"
        name = getattr(args, "name", None)
        if name:
            selected = []
            for target in all_targets:
                if target.kind == kind and target.name == name:
                    selected = [target]
                    break
            if not selected:
                raise SystemExit(f"pllvm: no {kind} target named '{name}'")
        else:
            selected = [target for target in all_targets if target.kind == kind]
        lib = [target for target in all_targets if target.kind == "lib"]
        return lib + selected
    selected = [
        target for target in all_targets if _kind_enabled(args, document, target.kind)
    ]
    requested_bin = getattr(args, "bin", None)
    if requested_bin:
        selected = [
            target
            for target in selected
            if target.kind != "bin" or target.name == requested_bin
        ]
        if not any(
            target.kind == "bin" and target.name == requested_bin for target in selected
        ):
            raise SystemExit(f"pllvm: no bin target named '{requested_bin}'")
    requested_test = getattr(args, "test_name", None)
    if requested_test:
        selected = [
            target
            for target in selected
            if target.kind != "test" or target.name == requested_test
        ]
    requested_bench = getattr(args, "bench_name", None)
    if requested_bench:
        selected = [
            target
            for target in selected
            if target.kind != "bench" or target.name == requested_bench
        ]
    requested_example = getattr(args, "example", None)
    if requested_example:
        selected = [
            target
            for target in selected
            if target.kind != "example" or target.name == requested_example
        ]
    if (
        command in ("build", "check")
        and not selected
        and not (getattr(args, "tests", False) or getattr(args, "benches", False))
    ):
        raise SystemExit("pllvm: manifest has no selected targets")
    return selected


def host_executable(path: Path) -> Path:
    """Match the name clang produces for a Windows executable target."""
    if os.name == "nt" and not path.suffix:
        return path.with_suffix(".exe")
    return path


def target_output_path(output_dir: Path, target: Target) -> Path:
    if target.kind == "lib":
        return output_dir / target.name
    if target.kind == "bin":
        return host_executable(output_dir / target.name)
    directory = {"test": "tests", "bench": "benches", "example": "examples"}[
        target.kind
    ]
    return host_executable(output_dir / directory / target.name)


def _filter_required_features(
    targets: list[Target], features: set[str]
) -> tuple[list[Target], list[str]]:
    selected: list[Target] = []
    missing: list[str] = []
    for target in targets:
        absent = [
            feature for feature in target.required_features if feature not in features
        ]
        if absent:
            missing.extend(absent)
            continue
        selected.append(target)
    return selected, missing


def _module_name(
    package_name: str, root: Path, source: Path, base: Path, flat_stem: bool
) -> str:
    try:
        relative = source.relative_to(base)
    except ValueError:
        relative = Path(source.name)
    if flat_stem:
        return f"{package_name}.{relative.stem}"
    parts = list(relative.with_suffix("").parts)
    return ".".join([package_name, *parts])


def _module_artifact_path(
    directory: Path, package_name: str, module: str, suffix: str
) -> Path:
    relative = module.removeprefix(package_name + ".")
    parts = relative.split(".") if relative else [package_name]
    return directory.joinpath(*parts).with_suffix(suffix)


def _module_codegen_settings(
    document, package_name: str, root: Path, source: Path, module: str
) -> dict:
    """Return the [codegen.modules] entry that applies to a module."""
    codegen = document.get("codegen", {})
    if not isinstance(codegen, dict):
        return {}
    modules = codegen.get("modules", {})
    if not isinstance(modules, dict):
        return {}
    try:
        relative = source.relative_to(root).as_posix()
    except ValueError:
        relative = source.name
    keys = [
        module,
        module.removeprefix(package_name + "."),
        relative,
        source.stem,
    ]
    for key in dict.fromkeys(keys):
        table = modules.get(key)
        if isinstance(table, dict):
            return table
    return {}


def _module_codegen_flags(settings: dict, for_export: bool = False) -> list[str]:
    """Translate a [codegen.modules] entry into compiler or Makefile flags."""
    flags: list[str] = []
    opt_level = settings.get("opt-level")
    if opt_level is not None:
        flags.append(f"-O{opt_level}")
    if "lto" not in settings:
        return flags
    lto = settings["lto"]
    if lto is False or lto in ("false", "none", "off"):
        flags.append("-fno-lto" if for_export else "--lto")
        if not for_export:
            flags.append("none")
    elif lto is True or lto == "full":
        flags.append("-flto" if for_export else "--lto")
        if not for_export:
            flags.append("full")
    elif lto == "thin":
        flags.append("-flto=thin" if for_export else "--lto")
        if not for_export:
            flags.append("thin")
    return flags


def _support_sources(root: Path, targets: list[Target], kind: str) -> list[Path]:
    if kind in ("lib", "bin"):
        entry_kinds = ("lib", "bin")
        base = root / "src"
    else:
        entry_kinds = (kind,)
        base = root / DEFAULT_TARGET_DIR[kind]
    target_paths = {
        target.source.resolve() for target in targets if target.kind in entry_kinds
    }
    if not base.is_dir():
        return []
    sources = []
    for source in sorted(base.rglob("*.pll")):
        if source.resolve() in target_paths:
            continue
        sources.append(source)
    return sources


def _module_search_dirs(base: Path) -> list[Path]:
    """Directories below a source root that can contain package modules."""
    if not base.is_dir():
        return []
    directories = {base.resolve()}
    directories.update(path.parent.resolve() for path in base.rglob("*.pll"))
    return sorted(directories)


def precompile_sources(
    root: Path,
    package_name: str,
    sources: list[Path],
    base: Path,
    flags: list[str],
    cache_dir: Path,
    jobs: int,
    flat_stem: bool = False,
    package_mapping: str | None = None,
    slots: threading.BoundedSemaphore | None = None,
    document=None,
) -> int:
    modules: dict[Path, str] = {}
    inverse: dict[str, Path] = {}
    for source in sources:
        key = _module_name(package_name, root, source, base, flat_stem)
        if key in inverse:
            raise SystemExit(f"pllvm: duplicate module name '{key}' for '{source}'")
        inverse[key] = source.resolve()
        modules[source.resolve()] = key

    prebuilt = cache_dir / "prebuilt"
    prebuilt.mkdir(parents=True, exist_ok=True)
    # A regenerated package can rename or remove support modules. Remove
    # prebuilt objects and interfaces that no longer have a source so they are
    # not linked into targets or exported through the package API.
    expected = {
        _module_artifact_path(prebuilt, package_name, modules[path], ".o")
        for path in modules
    }
    expected.update(
        _module_artifact_path(prebuilt, package_name, modules[path], ".plli")
        for path in modules
    )
    for stale in prebuilt.rglob("*"):
        if stale.is_file() and stale not in expected:
            stale.unlink()
    for directory in sorted(
        (path for path in prebuilt.rglob("*") if path.is_dir()), reverse=True
    ):
        if not any(directory.iterdir()):
            directory.rmdir()
    if not modules:
        return 0

    dependencies: dict[Path, set[Path]] = {path: set() for path in modules}
    import_pattern = re.compile(r"^\s*import\s+([A-Za-z_][A-Za-z0-9_.]*)", re.MULTILINE)
    by_module = {module: path for path, module in modules.items()}
    for path in modules:
        try:
            text = path.read_text()
        except OSError:
            continue
        for name in import_pattern.findall(text):
            if name.startswith("pllvm."):
                continue
            full = (
                name
                if name.startswith(package_name + ".")
                else f"{package_name}.{name}"
            )
            target = by_module.get(full)
            if target is None and "." not in name:
                matches = [
                    candidate
                    for module_name, candidate in by_module.items()
                    if module_name.removeprefix(package_name + ".").split(".")[-1]
                    == name
                ]
                if len(matches) == 1:
                    target = matches[0]
            if target is not None and target != path:
                dependencies[path].add(target)
    built: set[Path] = set()
    remaining = dict(dependencies)
    while remaining:
        ready = [path for path, deps in remaining.items() if deps.issubset(built)]
        if not ready:
            raise SystemExit(
                "pllvm: dependency cycle among package modules: "
                + ", ".join(sorted(path.name for path in remaining))
            )
        # A package module may import another module by stem from a different
        # source directory. Every directory that owns a package source is a
        # module search path, not just the directory of the importing file.
        search_dirs = _module_search_dirs(base)
        commands = []
        for path in ready:
            module = modules[path]
            object_path = _module_artifact_path(prebuilt, package_name, module, ".o")
            interface_path = _module_artifact_path(
                prebuilt, package_name, module, ".plli"
            )
            object_path.parent.mkdir(parents=True, exist_ok=True)
            interface_path.parent.mkdir(parents=True, exist_ok=True)
            command = [
                compiler(),
                str(path),
                "--module-path",
                module,
                "--emit-obj",
                "-o",
                str(object_path),
                "--emit-interface",
                str(interface_path),
                "--cache-dir",
                str(cache_dir),
                *flags,
                "--module-root",
                f"{package_name}={base}",
            ]
            for directory in sorted(search_dirs):
                command.extend(["-I", str(directory)])
            if package_mapping:
                command.extend(["--package", package_mapping])
            if document is not None:
                settings = _module_codegen_settings(
                    document, package_name, root, path, module
                )
                command.extend(_module_codegen_flags(settings))
            commands.append(command)

        def run_command(command):
            if slots is None:
                return subprocess.run(command, capture_output=True, text=True)
            with slots:
                return subprocess.run(command, capture_output=True, text=True)

        with concurrent.futures.ThreadPoolExecutor(
            max_workers=max(1, min(int(jobs), len(commands)))
        ) as executor:
            results = list(executor.map(run_command, commands))
        for path, result in zip(ready, results, strict=True):
            if result.returncode != 0:
                if result.stdout:
                    sys.stderr.write(result.stdout)
                if result.stderr:
                    sys.stderr.write(result.stderr)
                return result.returncode
            built.add(path)
            del remaining[path]
    return 0


def prepare_package_api(root: Path, profile: str, target: str | None) -> Path | None:
    """Expose the package's own precompiled interfaces to its test targets."""
    cache = package_output_dir(root, profile, target) / "cache"
    prebuilt = cache / "prebuilt"
    if not prebuilt.is_dir():
        return None
    api_dir = package_output_dir(root, profile, target) / "api"
    source_dir = api_dir / "src"
    shutil.rmtree(api_dir, ignore_errors=True)
    source_dir.mkdir(parents=True, exist_ok=True)
    for interface in sorted(prebuilt.rglob("*.plli")):
        destination = source_dir / interface.relative_to(prebuilt)
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(interface, destination)
    document = load_manifest(root / MANIFEST)
    libraries = collect_targets(document, root, kinds=("lib",))
    if libraries:
        name = libraries[0].name
        source = package_output_dir(root, profile, target) / "cache" / f"{name}.plli"
        if source.exists():
            shutil.copy2(source, source_dir / "lib.plli")
            shutil.copy2(source, api_dir / "lib.plli")
            if name != "lib":
                shutil.copy2(source, source_dir / f"{name}.plli")
    return api_dir if any(source_dir.iterdir()) else None


def workspace_selection(start: Path, args) -> tuple[Path | None, list[Path]]:
    manifest = find_manifest(start)
    root = manifest.parent.resolve()
    workspace = workspace_root_for_package(root)
    if workspace is None:
        return None, [root]
    document = load_manifest(workspace / MANIFEST)
    requested = [str(name) for name in getattr(args, "package", []) or []]
    members = workspace_members(workspace, document)
    if requested:
        selected = []
        for name in requested:
            match = [member for member in members if package_name_for(member) == name]
            if not match:
                raise SystemExit(f"pllvm: no workspace package named '{name}'")
            for member in match:
                if member not in selected:
                    selected.append(member)
        return workspace, selected
    if getattr(args, "workspace", False):
        return workspace, members
    if root == workspace:
        return workspace, workspace_default_members(workspace, document)
    return workspace, [root]


def command_build(args: argparse.Namespace) -> int:
    root_override = getattr(args, "root", None)
    start = Path(root_override) if root_override else Path.cwd()
    if not getattr(args, "single_package", False):
        workspace, members = workspace_selection(start, args)
        if workspace is not None and (
            len(members) != 1 or members[0] != start.resolve()
        ):
            union = _workspace_lock_document(workspace)
            patches = union.get("patch", {})
            if not isinstance(patches, dict):
                patches = {}
            offline = bool(getattr(args, "offline", False))
            fetch_dependency_graph(workspace, union, patches, offline)
            ensure_lock(workspace, union, offline)
            state = getattr(args, "build_state", None) or BuildState()
            if state.feature_plans is None:
                with state.lock:
                    if state.feature_plans is None:
                        state.feature_plans = plan_workspace_features(
                            members,
                            patches,
                            offline,
                            getattr(args, "features", None),
                            bool(getattr(args, "all_features", False)),
                            bool(getattr(args, "no_default_features", False)),
                        )
            nested_args = []
            for member in members:
                nested = argparse.Namespace(**vars(args))
                nested.root = member
                nested.single_package = True
                nested.package = []
                nested.workspace = False
                nested.build_state = state
                nested.build_stack = (workspace,)
                nested_args.append(nested)
            jobs = getattr(args, "jobs", None) or min(32, os.cpu_count() or 1)
            results = []
            with concurrent.futures.ThreadPoolExecutor(
                max_workers=max(1, min(int(jobs), len(nested_args)))
            ) as executor:
                futures = [
                    executor.submit(command_build, nested) for nested in nested_args
                ]
                for future in futures:
                    results.append(future.result())
            return 0 if all(result == 0 for result in results) else 1
    root = find_manifest(start).parent
    stack = tuple(getattr(args, "build_stack", ()))
    if root in stack:
        raise SystemExit(f"pllvm: dependency cycle at '{root}'")
    state = getattr(args, "build_state", None)
    if state is None:
        state = BuildState()
    with state.lock:
        if root in state.built:
            return 0
        event = state.building.get(root)
        if event is None:
            event = threading.Event()
            state.building[root] = event
            owner = True
        else:
            owner = False
    if not owner:
        event.wait()
        if root in state.failed:
            failure = state.failed[root]
            raise SystemExit(str(failure)) from failure
        return 0
    try:
        result = _build_package(args, state, root)
    except BaseException as error:
        with state.lock:
            state.failed[root] = error
        raise
    finally:
        with state.lock:
            state.building.pop(root, None)
            event.set()
    if result == 0:
        with state.lock:
            state.built.add(root)
    else:
        with state.lock:
            state.failed[root] = SystemExit(f"build failed for '{root}'")
    return result


def _build_environment(
    document,
    root: Path,
    profile: str,
    profile_config: dict,
    target: str | None,
    jobs: int,
) -> dict[str, str]:
    package = document.get("package", {})
    if not isinstance(package, dict):
        package = {}
    environment = dict(os.environ)
    values = {
        "PLLVM_MANIFEST_DIR": str(root),
        "PLLVM_PKG_NAME": str(package.get("name", root.name)),
        "PLLVM_PKG_VERSION": str(package.get("version", "0.0.0")),
        "PLLVM_PKG_AUTHORS": str(package.get("authors", "")),
        "PLLVM_PKG_DESCRIPTION": str(package.get("description", "")),
        "PLLVM_PKG_HOMEPAGE": str(package.get("homepage", "")),
        "PLLVM_PKG_REPOSITORY": str(package.get("repository", "")),
        "PLLVM_PKG_LICENSE": str(package.get("license", "")),
        "PLLVM_PKG_LICENSE_FILE": str(package.get("license-file", "")),
        "PLLVM_PKG_DIALECT": str(package.get("dialect", "")),
        "PLLVM_OUT_DIR": "",
        "PLLVM_TARGET": target or "",
        "PLLVM_HOST": host_target_triple(),
        "PLLVM_PROFILE": profile,
        "PLLVM_OPT_LEVEL": str(profile_config.get("opt-level", "")),
        "PLLVM_DEBUG": str(profile_config.get("debug", "")),
        "PLLVM_NUM_JOBS": str(jobs),
        "PLLVM": compiler(),
    }
    environment.update(values)
    return environment


def _target_key(target: Target) -> str:
    if target.kind in ("lib", "bin"):
        return target.name
    return f"{target.kind}/{target.name}"


def _build_package(args: argparse.Namespace, state: BuildState, root: Path) -> int:
    manifest_path = root / MANIFEST
    document = load_manifest(manifest_path)
    validate_manifest(document, root)
    package = document.get("package", {})
    package_name = str(package.get("name", root.name))
    with state.lock:
        previous = state.packages.get(package_name)
        if previous is not None and previous != root:
            raise SystemExit(
                f"pllvm: package '{package_name}' resolves to both "
                f"'{previous}' and '{root}'"
            )
        state.packages[package_name] = root
    requested_profile = getattr(args, "profile", None)
    if requested_profile:
        profile = str(requested_profile)
    else:
        profile = "release" if args.release else "dev"
    workspace = workspace_root_for_package(root)
    workspace_document = None
    if workspace is not None and workspace != root.resolve():
        workspace_document = load_manifest(workspace / MANIFEST)
    profile_config = resolve_profile(
        document, profile, package_name, workspace_document
    )
    inherited_patches = getattr(args, "patches", None)
    patches = dict(inherited_patches) if isinstance(inherited_patches, dict) else {}
    if workspace_document is not None:
        workspace_patches = workspace_document.get("patch", {})
        if isinstance(workspace_patches, dict):
            patches.update(workspace_patches)
    own_patches = document.get("patch", {})
    if isinstance(own_patches, dict):
        patches.update(own_patches)
    offline = bool(getattr(args, "offline", False))
    fetch_dependency_graph(root, document, patches, offline)
    ensure_lock(root, document, offline)

    with state.lock:
        plans = state.feature_plans
    if plans is None or root.resolve() not in plans:
        plans = plan_feature_graph(
            root,
            document,
            patches,
            offline,
            getattr(args, "features", None),
            bool(getattr(args, "all_features", False)),
            bool(getattr(args, "no_default_features", False)),
        )
        with state.lock:
            state.feature_plans = plans
    selection = plans.get(root.resolve())
    if selection is None:
        selection = resolve_features(
            document,
            getattr(args, "features", None),
            bool(getattr(args, "all_features", False)),
            bool(getattr(args, "no_default_features", False)),
        )
    enabled_by_root = {path: plan.enabled_dependencies for path, plan in plans.items()}

    output_dir = package_output_dir(root, profile, args.target)
    output_dir.mkdir(parents=True, exist_ok=True)
    jobs = getattr(args, "jobs", None) or min(32, os.cpu_count() or 1)
    slots = state.limiter(jobs)

    def dependency_roots(table: str, feature_aware: bool) -> list[Path]:
        roots: list[Path] = []
        dependencies = document.get(table, {})
        if not isinstance(dependencies, dict):
            return roots
        for name, spec in dependencies.items():
            effective, _ = _effective_dependency(str(name), spec, patches)
            if not isinstance(effective, dict):
                continue
            if (
                feature_aware
                and effective.get("optional") is True
                and (str(name) not in selection.enabled_dependencies)
            ):
                continue
            if "git" in effective:
                dependency_root = ensure_git_dependency(
                    str(name), effective, root, offline
                )
            elif "path" in effective:
                dependency_root = (root / str(effective["path"])).resolve()
            else:
                raise SystemExit(
                    f"pllvm: dependency '{name}' is not a path or git source"
                )
            if not (dependency_root / MANIFEST).exists():
                raise SystemExit(
                    f"pllvm: dependency '{name}' has no {MANIFEST} in "
                    f"'{dependency_root}'"
                )
            if dependency_root not in roots:
                roots.append(dependency_root)
        return roots

    dependencies_roots = dependency_roots("dependencies", True)
    build_roots = dependency_roots("build-dependencies", False)
    build_root_keys = {root.resolve() for root in build_roots}
    all_roots = list(dict.fromkeys(dependencies_roots + build_roots))
    stack = tuple(getattr(args, "build_stack", ()))
    if all_roots:
        with concurrent.futures.ThreadPoolExecutor(
            max_workers=max(1, int(jobs))
        ) as executor:
            futures = []
            for dependency_root in all_roots:
                dep_document = load_manifest(dependency_root / MANIFEST)
                dep_name = str(
                    dep_document.get("package", {}).get("name", dependency_root.name)
                )
                spec = None
                spec_key = dep_name
                for table in ("dependencies", "build-dependencies"):
                    entries = document.get(table, {})
                    if not isinstance(entries, dict):
                        continue
                    for name, candidate in entries.items():
                        effective, _ = _effective_dependency(
                            str(name), candidate, patches
                        )
                        if not isinstance(effective, dict):
                            continue
                        try:
                            candidate_root = _dependency_root(
                                root, str(name), effective, offline
                            ).resolve()
                        except SystemExit:
                            continue
                        if candidate_root == dependency_root.resolve():
                            spec = effective
                            spec_key = str(name)
                            break
                    if spec is not None:
                        break
                features: list[str] = []
                defaults = True
                if isinstance(spec, dict):
                    features, defaults = dependency_feature_requests(
                        spec, selection, spec_key
                    )
                nested = argparse.Namespace(
                    command="build",
                    release=args.release,
                    profile=getattr(args, "profile", None),
                    target=(
                        None
                        if dependency_root.resolve() in build_root_keys
                        else getattr(args, "target", None)
                    ),
                    offline=getattr(args, "offline", False),
                    jobs=getattr(args, "jobs", None),
                    python=getattr(args, "python", None),
                    root=dependency_root,
                    build_stack=(*stack, root),
                    build_state=state,
                    patches=patches,
                    features=features,
                    all_features=False,
                    no_default_features=not defaults,
                    single_package=True,
                )
                futures.append(executor.submit(command_build, nested))
            for future in futures:
                if future.result() != 0:
                    return 1
    for dependency_root in dependencies_roots:
        prepare_dependency_api(dependency_root, profile, args.target)
    flags = dependency_flags(
        document, root, profile, args.target, offline, patches, enabled_by_root
    )
    for object_path in dependency_library_objects(
        root, profile, args.target, patches, None, enabled_by_root
    ):
        flags.extend(["--link-object", object_path])
    dialect = package.get("dialect")
    if dialect is not None:
        flags.extend(["--dialect", str(dialect)])
    codegen = document.get("codegen", {})
    if isinstance(codegen, dict):
        if codegen.get("target-cpu"):
            flags.extend(["--target-cpu", str(codegen["target-cpu"])])
        if codegen.get("target-features"):
            features = codegen["target-features"]
            if isinstance(features, list):
                features = ",".join(str(feature) for feature in features)
            flags.extend(["--target-features", str(features)])
        if codegen.get("tune-cpu"):
            flags.extend(["--tune-cpu", str(codegen["tune-cpu"])])
        if codegen.get("default-nounwind"):
            flags.append("--default-nounwind")
        if codegen.get("default-noundef"):
            flags.append("--default-noundef")
        if codegen.get("default-fast-math"):
            value = codegen["default-fast-math"]
            if isinstance(value, list):
                value = ",".join(str(flag) for flag in value)
            flags.extend(["--default-fast-math", str(value)])
    c_config = document.get("c", {})
    if isinstance(c_config, dict):
        for directory in c_config.get("include-dirs", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = root / path
            flags.extend(["-I", str(path)])
        for directory in c_config.get("system-include-dirs", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = root / path
            flags.extend(["-isystem", str(path)])
        for define in c_config.get("defines", []):
            flags.extend(["-D", str(define)])
        if c_config.get("standard"):
            flags.extend(["-std", str(c_config["standard"])])
    profile_flags = _profile_cfg_flags(profile, profile_config)
    for cfg in profile_flags:
        flags.extend(["--cfg", cfg])
    for cfg in _feature_cfgs(selection):
        flags.extend(["--cfg", cfg])
    opt_level = profile_config.get("opt-level")
    if opt_level is not None:
        flags.append(f"-O{opt_level}")
    elif args.release:
        flags.append("-O2")
    debug = profile_config.get("debug")
    if debug is True or debug in ("full", True):
        flags.append("-g")
    elif debug in ("line-tables", "line-tables-only"):
        flags.append("-gline-tables-only")
    split_debug = profile_config.get("split-debuginfo")
    if split_debug:
        split_kind = str(split_debug)
        if split_kind == "unpacked":
            flags.append("--split-dwarf")
        elif split_kind == "packed":
            if not debug and debug not in ("line-tables", "line-tables-only"):
                flags.append("-gline-tables-only")
        elif split_kind != "off":
            raise SystemExit(
                f"pllvm: profile '{profile}' has invalid split-debuginfo '{split_kind}'"
            )

    if str(profile_config.get("debug-info-format", "dwarf")) == "codeview":
        flags.append("-gcodeview")
    if profile_config.get("lto"):
        flags.extend(["--lto", str(profile_config["lto"])])
    if profile_config.get("strip"):
        flags.extend(["--strip", str(profile_config["strip"]).lower()])
    if profile_config.get("codegen-units"):
        flags.extend(["--codegen-units", str(profile_config["codegen-units"])])
    pgo_mode = profile_config.get("pgo")
    pgo_kind = str(profile_config.get("pgo-kind", "ir"))
    pgo_profile = profile_config.get("pgo-profile")
    if pgo_mode == "generate":
        if pgo_kind == "sample":
            raise SystemExit(
                f"pllvm: profile '{profile}' cannot combine pgo = "
                f'"generate" with pgo-kind = "sample"'
            )
        flags.append("--pgo-generate")
        if pgo_kind in ("cs", "context", "context-sensitive"):
            flags.append("--pgo-context-sensitive")
    elif pgo_mode in ("use", "sample"):
        if pgo_profile is None:
            raise SystemExit(
                f"pllvm: profile '{profile}' enables PGO without pgo-profile"
            )
        if pgo_mode == "sample" or pgo_kind == "sample":
            flags.extend(["--pgo-sample", str(pgo_profile)])
        else:
            flags.extend(["--pgo-use", str(pgo_profile)])
    if args.target:
        flags.extend(["--target", args.target])
    cache_dir = output_dir / "cache"
    flags.extend(["--cache-dir", str(cache_dir)])

    check_mode = bool(getattr(args, "check", False))
    check_flags = ["--check"] if check_mode else []
    remark_options = _remark_options(args)

    check_files = list(getattr(args, "check_files", None) or [])
    if check_files:
        search_dirs: list[Path] = []
        for directory in ("src", "tests", "benches", "examples"):
            search_dirs.extend(_module_search_dirs(root / directory))
        target_list = collect_targets(document, root)
        for value in check_files:
            source = Path(value)
            if not source.is_absolute():
                source = (Path.cwd() / source).resolve()
            if not source.is_file():
                raise SystemExit(f"pllvm: source file '{source}' not found")
            module_path = f"{package_name}.{source.stem}"
            for target in target_list:
                if target.source.resolve() != source:
                    continue
                module_path = (
                    package_name
                    if target.is_library
                    else f"{package_name}.{source.stem}"
                )
                break
            module_flags = _module_codegen_flags(
                _module_codegen_settings(
                    document, package_name, root, source, module_path
                )
            )
            command = [
                compiler(),
                str(source),
                "--check",
                "--module-path",
                module_path,
            ]
            for directory in ("src", "tests", "benches", "examples"):
                path = root / directory
                if path.is_dir():
                    command.extend(["--module-root", f"{package_name}={path}"])
            command.extend([*flags, *module_flags])
            for directory in sorted(set(search_dirs)):
                command.extend(["-I", str(directory)])
            print(" ".join(command), flush=True)
            with slots:
                result = subprocess.run(command)
            if result.returncode != 0:
                return result.returncode
        return 0

    build_config = document.get("build", {})
    if isinstance(build_config, dict):
        libraries = build_config.get("libs", [])
        if isinstance(libraries, str):
            libraries = [libraries]
        for library in libraries:
            flags.extend(["-l", str(library)])
        for directory in build_config.get("link-search", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = root / path
            flags.extend(["-L", str(path)])
        link_args = build_config.get("link-args", [])
        if isinstance(link_args, str):
            link_args = [link_args]
        for argument in link_args:
            flags.extend(["--link-arg", str(argument)])

    all_targets = collect_targets(document, root)
    targets = select_targets(args, document, root)
    has_explicit_request = bool(
        getattr(args, "bin", None)
        or getattr(args, "test_name", None)
        or getattr(args, "bench_name", None)
        or getattr(args, "example", None)
    )
    eligible: list[Target] = []
    for target in targets:
        absent = [
            feature
            for feature in target.required_features
            if feature not in selection.active
        ]
        if absent:
            if has_explicit_request:
                raise SystemExit(
                    f"pllvm: target '{target.name}' requires features: "
                    + ", ".join(absent)
                )
            continue
        eligible.append(target)
    targets = eligible

    include_dir = output_dir / "include"
    include_dir.mkdir(parents=True, exist_ok=True)
    for target in all_targets:
        if target.kind in ("lib", "bin") and not target.source.exists():
            raise SystemExit(f"pllvm: source file '{target.source}' not found")
    for target in targets:
        if not target.source.exists():
            if target.kind in ("lib", "bin"):
                raise SystemExit(f"pllvm: source file '{target.source}' not found")
            if has_explicit_request:
                raise SystemExit(f"pllvm: source file '{target.source}' not found")

    script_name = "build.py"
    if isinstance(build_config, dict) and build_config.get("script"):
        script_name = str(build_config["script"])
    build_script = root / script_name
    configured_script = isinstance(build_config, dict) and bool(
        build_config.get("script")
    )
    if configured_script and not build_script.exists():
        raise SystemExit(f"pllvm: configured build script '{build_script}' not found")
    environment = _build_environment(
        document, root, profile, profile_config, args.target, jobs
    )
    environment["PLLVM_OUT_DIR"] = str(output_dir)
    build_dependency_dirs: dict[str, str] = {}
    for build_root in build_roots:
        dep_name = package_name_for(build_root)
        build_dependency_dirs[dep_name] = str(build_root)
        key = "".join(
            character if character.isalnum() else "_" for character in dep_name
        ).upper()
        environment[f"PLLVM_BUILD_DEP_{key}_DIR"] = str(build_root)
        # Build dependencies run on the host, even when the package is
        # cross-compiled.
        environment[f"PLLVM_BUILD_DEP_{key}_BUILD"] = str(
            package_output_dir(build_root, profile, None)
        )
    context_cfgs = _profile_cfg_flags(profile, profile_config)
    context_cfgs.extend(_feature_cfgs(selection))
    if build_script.exists():
        context = BuildContext(
            root,
            package_name,
            profile,
            args.target,
            output_dir,
            context_cfgs,
            environment,
            flags + check_flags,
        )
        context.build_dependencies = build_dependency_dirs
        context.targets = [
            {
                "name": target.name,
                "kind": target.kind,
                "source": str(target.source.relative_to(root)),
                "module": (
                    package_name
                    if target.is_library
                    else (
                        target.name
                        if target.kind == "bin"
                        else f"{package_name}.{target.source.stem}"
                    )
                ),
                "library": target.is_library,
                "output": str(
                    target_output_path(output_dir, target).relative_to(output_dir)
                ),
                "extra_flags": _module_codegen_flags(
                    _module_codegen_settings(
                        document,
                        package_name,
                        root,
                        target.source,
                        (
                            package_name
                            if target.is_library
                            else f"{package_name}.{target.source.stem}"
                        ),
                    )
                ),
            }
            for target in targets
        ]
        interpreter = resolve_build_python(getattr(args, "python", None))
        cached = load_build_script_cache(build_script, root, output_dir)
        if cached is not None:
            print(f"build script {build_script} is up to date")
            apply_build_script_result(context, cached)
        else:
            print(f"running build script {build_script}")
            run_build_script(build_script, context, interpreter)
            save_build_script_cache(
                build_script,
                root,
                output_dir,
                context,
                {
                    "cfgs": context.cfgs,
                    "extra_objects": context.extra_objects,
                    "extra_libs": context.extra_libs,
                    "link_search_paths": context.link_search_paths,
                    "rerun_paths": context.rerun_paths,
                    "rerun_env": context.rerun_env,
                    "default_called": context.default_called,
                    "built": context.built,
                    "headers": context.headers,
                    "interfaces": context.interfaces,
                    "build_dependencies": context.build_dependencies,
                },
            )
        for cfg in context.cfgs:
            if cfg not in context_cfgs:
                flags.extend(["--cfg", cfg])
        for library in context.extra_libs:
            flags.extend(["-l", str(library)])
        for directory in context.link_search_paths:
            flags.extend(["-L", str(directory)])
        for path in context.extra_objects:
            flags.extend(["--link-object", str(path)])
        if context.default_called:
            metadata = {
                "targets": context.built,
                "headers": context.headers,
                "interfaces": context.interfaces,
            }
            pgo_output = profile_config.get("pgo-output")
            if pgo_output:
                output_path = Path(str(pgo_output))
                if not output_path.is_absolute():
                    output_path = root / output_path
                output_path.mkdir(parents=True, exist_ok=True)
                metadata["pgo-output"] = str(output_path)
            pgo_profile = profile_config.get("pgo-profile")
            if pgo_profile:
                profile_path = Path(str(pgo_profile))
                if not profile_path.is_absolute():
                    profile_path = root / profile_path
                metadata["pgo-profile"] = str(profile_path)
            (output_dir / "build.json").write_text(json.dumps(metadata, indent=2))
            return 0
        build_custom = {
            "targets": {
                str(Path(path).stem): str(path) for path in context.extra_objects
            },
        }
        (output_dir / "build.json").write_text(json.dumps(build_custom, indent=2))
        return 0
    if not targets:
        if (
            getattr(args, "command", "") in ("test", "bench")
            or getattr(args, "tests", False)
            or getattr(args, "benches", False)
        ):
            return 0
        raise SystemExit("pllvm: manifest has no selected targets")

    src_sources = _support_sources(root, all_targets, "lib")
    precompile_status = precompile_sources(
        root,
        package_name,
        src_sources,
        root / "src",
        flags + check_flags,
        cache_dir,
        jobs,
        slots=slots,
        document=document,
    )
    if precompile_status != 0:
        return precompile_status
    support_objects: dict[str, list[str]] = {
        "lib": [],
        "bin": [],
        "test": [],
        "bench": [],
        "example": [],
    }
    support_objects["lib"] = [
        str(path) for path in sorted((cache_dir / "prebuilt").rglob("*.o"))
    ]
    support_objects["bin"] = list(support_objects["lib"])
    for kind in ("test", "bench", "example"):
        sources = _support_sources(root, all_targets, kind)
        status = precompile_sources(
            root,
            package_name,
            sources,
            root / DEFAULT_TARGET_DIR[kind],
            flags + check_flags,
            cache_dir / f"prebuilt-{kind}s",
            jobs,
            flat_stem=False,
            slots=slots,
            document=document,
        )
        if status != 0:
            return status
        if kind == "test":
            support_objects[kind] = [
                str(path)
                for path in sorted((cache_dir / "prebuilt-tests").rglob("*.o"))
            ]
        else:
            support_objects[kind] = support_objects["lib"] + [
                str(path)
                for path in sorted((cache_dir / f"prebuilt-{kind}s").rglob("*.o"))
            ]

    custom_headers = False
    for target in targets:
        try:
            if "#[c_header" in target.source.read_text():
                custom_headers = True
        except OSError:
            pass

    emit_llvm_text = bool(getattr(args, "emit_llvm_text", False))

    def build_target(target: Target, group_flags: list[str]):
        name = target.name
        source = target.source
        is_library = target.is_library
        module_path = package_name if is_library else f"{package_name}.{source.stem}"
        module_flags = _module_codegen_flags(
            _module_codegen_settings(document, package_name, root, source, module_path)
        )
        output = target_output_path(output_dir, target)
        if emit_llvm_text and not check_mode:
            output = output.parent / (output.name + ".ll")
        output.parent.mkdir(parents=True, exist_ok=True)
        if check_mode:
            command = [
                compiler(),
                str(source),
                "--check",
                "--module-path",
                module_path,
                *group_flags,
                *module_flags,
                *remark_options,
            ]
            if is_library:
                interface = output_dir / "cache" / f"{name}.plli"
                interface.parent.mkdir(parents=True, exist_ok=True)
                command.extend(["--emit-interface", str(interface)])
            print(" ".join(command), flush=True)
            with slots:
                result = subprocess.run(command)
            return result.returncode, output, None
        before = {path: path.stat().st_mtime_ns for path in include_dir.glob("*.h")}
        artifact = artifact_cache_path(
            root, profile, args.target, name, source, group_flags, profile_config
        )
        if artifact.is_dir() and not remark_options and not emit_llvm_text:
            cached_output = artifact / "output"
            if cached_output.exists():
                shutil.copy2(cached_output, output)
                for dwo in artifact.glob("*.dwo"):
                    shutil.copy2(dwo, output.parent / dwo.name)
                for header in artifact.glob("*.h"):
                    shutil.copy2(header, include_dir / header.name)
                if is_library:
                    cached_interface = artifact / f"{name}.plli"
                    if cached_interface.exists():
                        interface = output_dir / "cache" / f"{name}.plli"
                        interface.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(cached_interface, interface)
                headers = list(artifact.glob("*.h"))
                header = include_dir / (headers[0].name if headers else f"{name}.h")
                return 0, output, header
        command = [
            compiler(),
            str(source),
            "--module-path",
            module_path,
            "-o",
            str(output),
            "--emit-header-dir",
            str(include_dir),
            "--cache-dir",
            str(cache_dir),
            *group_flags,
            *module_flags,
            *remark_options,
        ]
        if emit_llvm_text:
            command.insert(2, "--emit-llvm-text")
        elif is_library:
            command.insert(2, "--emit-obj")
        if is_library:
            interface = output_dir / "cache" / f"{name}.plli"
            interface.parent.mkdir(parents=True, exist_ok=True)
            command.extend(["--emit-interface", str(interface)])
        print(" ".join(command), flush=True)
        with slots:
            result = subprocess.run(command)
        if result.returncode != 0:
            return result.returncode, None, None
        expected = include_dir / f"{name}.h"
        header = expected
        if not expected.exists():
            generated = [
                path
                for path in include_dir.glob("*.h")
                if before.get(path) != path.stat().st_mtime_ns
            ]
            if len(generated) != 1:
                return 1, None, None
            header = generated[0]
        if not output.exists():
            return 1, None, None
        if not emit_llvm_text:
            artifact.mkdir(parents=True, exist_ok=True)
            shutil.copy2(output, artifact / "output")
            dwo = output.with_suffix(".dwo")
            if dwo.exists():
                shutil.copy2(dwo, artifact / dwo.name)
            if header.exists():
                shutil.copy2(header, artifact / header.name)
            if is_library:
                interface = output_dir / "cache" / f"{name}.plli"
                if interface.exists():
                    shutil.copy2(interface, artifact / f"{name}.plli")
        return 0, output, header

    built: dict[str, Path] = {}
    headers: dict[str, Path] = {}
    interfaces: dict[str, Path] = {}
    library_output: Path | None = None
    package_api: Path | None = None
    for kind in TARGET_KINDS:
        group = [target for target in targets if target.kind == kind]
        if not group:
            continue
        group_flags = list(flags)
        prebuilt = cache_dir / "prebuilt"
        if prebuilt.is_dir():
            group_flags[0:0] = [
                "--module-root",
                f"{package_name}={prebuilt}",
            ]
            group_flags.extend(["-I", str(prebuilt)])
        if kind != "lib":
            # Targets can import the package's own library and support modules.
            # Expose the library interface and the precompiled module
            # interfaces, then link the objects that define them.
            if package_api is None:
                package_api = prepare_package_api(root, profile, args.target)
            if package_api is not None:
                group_flags[0:0] = [
                    "--module-root",
                    f"{package_name}={package_api / 'src'}",
                ]
                group_flags.extend(["--package", f"{package_name}={package_api}"])
                group_flags.extend(["-I", str(package_api / "src")])
            if library_output is not None:
                group_flags.extend(["--link-object", str(library_output)])
            if kind in ("test", "bench", "example"):
                kind_prebuilt = cache_dir / f"prebuilt-{kind}s"
                if kind_prebuilt.is_dir():
                    group_flags[0:0] = [
                        "--module-root",
                        f"{package_name}={kind_prebuilt}",
                    ]
                    group_flags.extend(["-I", str(kind_prebuilt)])
            for path in support_objects["lib"]:
                group_flags.extend(["--link-object", path])
            for path in support_objects[kind]:
                if path in support_objects["lib"]:
                    continue
                group_flags.extend(["--link-object", path])
        results = []
        if len(group) > 1 and not custom_headers:
            with concurrent.futures.ThreadPoolExecutor(
                max_workers=min(len(group), int(jobs))
            ) as executor:
                results = list(
                    executor.map(
                        lambda target, flags=group_flags: build_target(target, flags),
                        group,
                    )
                )
        else:
            results = [build_target(target, group_flags) for target in group]
        for target, (status, output, header) in zip(group, results, strict=True):
            if status != 0:
                return status
            if kind == "lib":
                library_output = output
            key = _target_key(target)
            built[key] = output
            if header is not None:
                headers[key] = header
            if target.is_library:
                interfaces[key] = output_dir / "cache" / f"{target.name}.plli"
    if built and not check_mode:
        metadata = {
            "targets": {key: str(path) for key, path in built.items()},
            "headers": {key: str(path) for key, path in headers.items()},
            "interfaces": {key: str(path) for key, path in interfaces.items()},
        }
        pgo_output = profile_config.get("pgo-output")
        if pgo_output:
            output_path = Path(str(pgo_output))
            if not output_path.is_absolute():
                output_path = root / output_path
            output_path.mkdir(parents=True, exist_ok=True)
            metadata["pgo-output"] = str(output_path)
        pgo_profile = profile_config.get("pgo-profile")
        if pgo_profile:
            profile_path = Path(str(pgo_profile))
            if not profile_path.is_absolute():
                profile_path = root / profile_path
            metadata["pgo-profile"] = str(profile_path)
        (output_dir / "build.json").write_text(json.dumps(metadata, indent=2))
    return 0


# ---------------------------------------------------------------------------
# Project export as preprocessed LLVM IR plus a Makefile.

EXPORT_MARKER = ".pllvm-export"


class ExportPackage:
    __slots__ = (
        "api_dir",
        "bench_support",
        "benches",
        "bins",
        "c_include_flags",
        "c_sources",
        "dep_roots",
        "deps",
        "dirname",
        "document",
        "example_support",
        "examples",
        "lib",
        "lib_module",
        "link_args_output",
        "link_search_flags",
        "modules",
        "name",
        "pgo_profile_rel",
        "profile_config",
        "root",
        "selection",
        "src_support",
        "target_modules",
        "targets",
        "test_support",
        "tests",
        "var",
    )

    def __init__(
        self,
        root: Path,
        document,
        name: str,
        profile_config: dict,
        selection: FeatureSelection,
    ) -> None:
        self.root = root
        self.document = document
        self.name = name
        self.profile_config = profile_config
        self.selection = selection
        self.targets: list[Target] = []
        self.lib: Target | None = None
        self.bins: list[Target] = []
        self.tests: list[Target] = []
        self.benches: list[Target] = []
        self.examples: list[Target] = []
        self.deps: list[str] = []
        self.dep_roots: list[Path] = []
        self.modules: dict[str, dict] = {}
        self.src_support: list[str] = []
        self.test_support: list[str] = []
        self.bench_support: list[str] = []
        self.example_support: list[str] = []
        self.target_modules: dict[tuple[str, str], str] = {}
        self.lib_module: str | None = None
        self.var = "pkg"
        self.dirname = name
        self.pgo_profile_rel: str | None = None
        self.link_search_flags: list[str] = []
        self.link_args_output: list[str] = []
        self.c_sources: list[str] = []
        self.c_include_flags: list[str] = []
        self.api_dir: Path | None = None


def _export_target_module(package_name: str, target: Target) -> str:
    if target.kind == "lib":
        return package_name
    return f"{package_name}.{target.source.stem}"


def _collect_export_package(
    root: Path,
    document,
    name: str,
    profile_config: dict,
    selection: FeatureSelection,
    full: bool,
    offline: bool,
    patches: dict,
) -> ExportPackage:
    package = ExportPackage(root, document, name, profile_config, selection)
    pgo_mode = profile_config.get("pgo")
    pgo_kind = str(profile_config.get("pgo-kind", "ir"))
    if pgo_mode == "generate" and pgo_kind == "sample":
        raise SystemExit(
            f"pllvm: package '{name}' cannot combine pgo = \"generate\" "
            f'with pgo-kind = "sample"'
        )
    build = document.get("build", {})
    script_name = "build.py"
    if isinstance(build, dict) and build.get("script"):
        script_name = str(build["script"])
    script = root / script_name
    if script.exists():
        raise SystemExit(
            f"pllvm: cannot export '{root}': custom build script "
            f"'{script_name}' is not supported"
        )

    all_targets = collect_targets(document, root)
    package.targets = [
        target
        for target in all_targets
        if all(feature in selection.active for feature in target.required_features)
    ]
    if full and not package.targets:
        raise SystemExit(f"pllvm: manifest has no selected targets in '{root}'")
    for target in package.targets:
        if re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*", target.name) is None:
            raise SystemExit(
                f"pllvm: target '{target.name}' cannot be exported: "
                "its name is not safe in a Makefile"
            )
        if target.kind == "lib":
            package.lib = target
        elif target.kind == "bin":
            package.bins.append(target)
        elif target.kind == "test" and full:
            package.tests.append(target)
        elif target.kind == "bench" and full:
            package.benches.append(target)
        elif target.kind == "example" and full:
            package.examples.append(target)
    if not full:
        package.bins = []
        package.tests = []
        package.benches = []
        package.examples = []

    def add_module(
        source: Path, module: str, role: str, target: Target | None = None
    ) -> None:
        existing = package.modules.get(module)
        if existing is not None:
            if existing["source"].resolve() != source.resolve():
                raise SystemExit(
                    f"pllvm: duplicate module name '{module}' in "
                    f"'{existing['source']}' and '{source}'"
                )
            return
        package.modules[module] = {
            "source": source.resolve(),
            "role": role,
            "target": target,
        }

    def unique_target_module(target: Target, kind: str) -> str:
        # Two target kinds may share a source stem; the exported IR files and
        # objects need distinct names even though target modules are never
        # imported by other modules. Keep the file stem as the last segment so
        # the compiler accepts the module path.
        module = _export_target_module(name, target)
        if module not in package.modules:
            return module
        candidate = f"{name}.{kind}.{target.source.stem}"
        index = 1
        while candidate in package.modules:
            index += 1
            candidate = f"{name}.{kind}{index}.{target.source.stem}"
        return candidate

    if package.lib is not None:
        package.lib_module = name
        add_module(package.lib.source, name, "lib", package.lib)
        package.target_modules[("lib", package.lib.name)] = name
    for target in package.bins:
        module = unique_target_module(target, "bin")
        add_module(target.source, module, "bin", target)
        package.target_modules[("bin", target.name)] = module
    for kind, targets in (
        ("test", package.tests),
        ("bench", package.benches),
        ("example", package.examples),
    ):
        for target in targets:
            module = unique_target_module(target, kind)
            add_module(target.source, module, kind, target)
            package.target_modules[(kind, target.name)] = module

    src_support = _support_sources(root, all_targets, "lib")
    for source in src_support:
        module = _module_name(name, root, source, root / "src", False)
        add_module(source, module, "src-support")
        package.src_support.append(module)
    for kind, attr in (
        ("test", "test_support"),
        ("bench", "bench_support"),
        ("example", "example_support"),
    ):
        if not full:
            continue
        base = root / DEFAULT_TARGET_DIR[kind]
        sources = _support_sources(root, all_targets, kind)
        modules = []
        for source in sources:
            module = _module_name(name, root, source, base, False)
            add_module(source, module, f"{kind}-support")
            modules.append(module)
        setattr(package, attr, modules)

    dependencies = document.get("dependencies", {})
    if isinstance(dependencies, dict):
        for dependency_name, spec in dependencies.items():
            effective, actual = _effective_dependency(
                str(dependency_name), spec, patches
            )
            if not isinstance(effective, dict):
                raise SystemExit(
                    f"pllvm: dependency '{dependency_name}' must be a string or table"
                )
            if effective.get("optional") is True and (
                str(dependency_name) not in selection.enabled_dependencies
            ):
                continue
            dependency_root = _dependency_root(
                root, str(dependency_name), effective, offline
            ).resolve()
            if not (dependency_root / MANIFEST).exists():
                raise SystemExit(
                    f"pllvm: dependency '{dependency_name}' has no {MANIFEST} "
                    f"in '{dependency_root}'"
                )
            dependency_document = load_manifest(dependency_root / MANIFEST)
            dependency_package = str(
                dependency_document.get("package", {}).get("name", dependency_root.name)
            )
            if dependency_package != actual:
                raise SystemExit(
                    f"pllvm: dependency '{dependency_name}' names package "
                    f"'{dependency_package}' but the manifest expects '{actual}'"
                )
            package.deps.append(dependency_package)
            package.dep_roots.append(dependency_root)
    return package


def _export_dep_closure(pkg: ExportPackage, by_name: dict[str, ExportPackage]):
    result: list[ExportPackage] = []
    seen: set[str] = set()

    def visit(current: ExportPackage) -> None:
        if current.name in seen:
            return
        seen.add(current.name)
        result.append(current)
        for dependency in current.deps:
            target = by_name.get(dependency)
            if target is not None:
                visit(target)

    visit(pkg)
    return result


def _export_package_order(
    packages: list[ExportPackage], by_name: dict[str, ExportPackage]
) -> list[ExportPackage]:
    order: list[ExportPackage] = []
    state: dict[str, int] = {}

    def visit(pkg: ExportPackage) -> None:
        status = state.get(pkg.name, 0)
        if status == 2:
            return
        if status == 1:
            raise SystemExit(f"pllvm: dependency cycle at package '{pkg.name}'")
        state[pkg.name] = 1
        for dependency in pkg.deps:
            target = by_name.get(dependency)
            if target is not None:
                visit(target)
        state[pkg.name] = 2
        order.append(pkg)

    for pkg in packages:
        visit(pkg)
    return order


def _export_compiler_flags(
    pkg: ExportPackage,
    packages: list[ExportPackage],
    args: argparse.Namespace,
    profile: str,
    own_mode: str = "source",
) -> list[str]:
    document = pkg.document
    package = document.get("package", {})
    flags: list[str] = []
    dialect = package.get("dialect")
    if dialect is not None:
        flags.extend(["--dialect", str(dialect)])
    codegen = document.get("codegen", {})
    if isinstance(codegen, dict):
        if codegen.get("target-cpu"):
            flags.extend(["--target-cpu", str(codegen["target-cpu"])])
        if codegen.get("target-features"):
            features = codegen["target-features"]
            if isinstance(features, list):
                features = ",".join(str(feature) for feature in features)
            flags.extend(["--target-features", str(features)])
        if codegen.get("tune-cpu"):
            flags.extend(["--tune-cpu", str(codegen["tune-cpu"])])
        if codegen.get("default-nounwind"):
            flags.append("--default-nounwind")
        if codegen.get("default-noundef"):
            flags.append("--default-noundef")
        if codegen.get("default-fast-math"):
            value = codegen["default-fast-math"]
            if isinstance(value, list):
                value = ",".join(str(flag) for flag in value)
            flags.extend(["--default-fast-math", str(value)])
    c_config = document.get("c", {})
    if isinstance(c_config, dict):
        for directory in c_config.get("include-dirs", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = pkg.root / path
            flags.extend(["-I", str(path)])
        for directory in c_config.get("system-include-dirs", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = pkg.root / path
            flags.extend(["-isystem", str(path)])
        for define in c_config.get("defines", []):
            flags.extend(["-D", str(define)])
        if c_config.get("standard"):
            flags.extend(["-std", str(c_config["standard"])])
    for cfg in _profile_cfg_flags(profile, pkg.profile_config):
        flags.extend(["--cfg", cfg])
    for cfg in _feature_cfgs(pkg.selection):
        flags.extend(["--cfg", cfg])
    opt_level = pkg.profile_config.get("opt-level")
    if opt_level is not None:
        flags.append(f"-O{opt_level}")
    elif getattr(args, "release", False):
        flags.append("-O2")
    debug = pkg.profile_config.get("debug")
    if debug is True or debug == "full":
        flags.append("-g")
    elif debug in ("line-tables", "line-tables-only"):
        flags.append("-gline-tables-only")
    if str(pkg.profile_config.get("debug-info-format", "dwarf")) == "codeview":
        flags.append("-gcodeview")
    if pkg.profile_config.get("strip"):
        flags.extend(["--strip", str(pkg.profile_config["strip"]).lower()])
    if pkg.profile_config.get("codegen-units"):
        flags.extend(["--codegen-units", str(pkg.profile_config["codegen-units"])])
    pgo_mode = pkg.profile_config.get("pgo")
    pgo_kind = str(pkg.profile_config.get("pgo-kind", "ir"))
    if pgo_mode == "generate":
        flags.append("--pgo-generate")
        if pgo_kind in ("cs", "context", "context-sensitive"):
            flags.append("--pgo-context-sensitive")
    if args.target:
        flags.extend(["--target", args.target])
    for other in packages:
        if other is pkg:
            mapping = (
                other.api_dir
                if own_mode == "api" and other.api_dir is not None
                else other.root
            )
        else:
            mapping = other.api_dir if other.api_dir is not None else other.root
        flags.extend(["--package", f"{other.name}={mapping}"])
        source = other.root / "src"
        if source.is_dir() and (other is pkg or other.api_dir is None):
            flags.extend(["--module-root", f"{other.name}={source}"])
            for directory in _module_search_dirs(source):
                flags.extend(["-I", str(directory)])
        if other is pkg and other.api_dir is not None and own_mode == "api":
            api_source = other.api_dir / "src"
            if api_source.is_dir():
                flags[0:0] = ["--module-root", f"{other.name}={api_source}"]
        if other is pkg:
            for directory in ("tests", "benches", "examples"):
                path = other.root / directory
                if path.is_dir():
                    flags.extend(["--module-root", f"{other.name}={path}"])
                for module_dir in _module_search_dirs(path):
                    flags.extend(["-I", str(module_dir)])
    for other in sorted(packages, key=lambda item: len(str(item.root)), reverse=True):
        flags.extend(["--path-remap", f"{other.root}=packages/{other.dirname}"])
    return flags


def _export_copy_link_search(pkg: ExportPackage, output: Path) -> None:
    flags: list[str] = []
    build = pkg.document.get("build", {})
    if not isinstance(build, dict):
        pkg.link_search_flags = flags
        return
    entries = build.get("link-search", [])
    if isinstance(entries, str):
        entries = [entries]
    for entry in entries:
        path = Path(str(entry))
        source = path if path.is_absolute() else pkg.root / path
        resolved_source = source.resolve()
        destination_root = output.resolve()
        if (
            source.is_dir()
            and resolved_source != destination_root
            and resolved_source not in destination_root.parents
        ):
            safe = re.sub(r"[^A-Za-z0-9_.-]", "_", str(path))
            destination = output / "native" / pkg.dirname / safe
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(source, destination, dirs_exist_ok=True)
            flags.append(f"-Lnative/{pkg.dirname}/{safe}")
        else:
            flags.append(f"-L{resolved_source}")
    pkg.link_search_flags = flags


C_SOURCE_SUFFIXES = {".c", ".C", ".cc", ".cpp", ".cxx", ".m", ".mm", ".s", ".S"}


def _export_copy_local_path(
    pkg: ExportPackage, output: Path, value: str
) -> tuple[str | None, bool]:
    """Copy a package-local path into the export tree.

    Returns the rewritten path and whether the source names a C-family input.
    Absolute paths outside the package and missing paths are left alone.
    """
    source = Path(value)
    candidate = source if source.is_absolute() else pkg.root / source
    try:
        resolved = candidate.resolve()
        package_root = pkg.root.resolve()
    except OSError:
        return None, False
    if resolved == package_root or package_root not in resolved.parents:
        return None, False
    if not candidate.exists():
        return None, False
    relative = resolved.relative_to(package_root)
    destination = output / "native" / pkg.dirname / relative
    if candidate.is_dir():
        destination.mkdir(parents=True, exist_ok=True)
        shutil.copytree(candidate, destination, dirs_exist_ok=True)
    else:
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(candidate, destination)
    return (
        destination.relative_to(output).as_posix(),
        candidate.suffix in C_SOURCE_SUFFIXES,
    )


def _export_copy_build_inputs(pkg: ExportPackage, output: Path) -> None:
    """Copy local C inputs and include directories referenced by the manifest."""
    include_flags: list[str] = []
    c_config = pkg.document.get("c", {})
    if isinstance(c_config, dict):
        for entry in c_config.get("include-dirs", []):
            value = str(entry)
            copied, _ = _export_copy_local_path(pkg, output, value)
            include_flags.extend(["-I", copied or value])
        for entry in c_config.get("system-include-dirs", []):
            value = str(entry)
            copied, _ = _export_copy_local_path(pkg, output, value)
            include_flags.extend(["-isystem", copied or value])
        for define in c_config.get("defines", []):
            include_flags.append(f"-D{define}")
        if c_config.get("standard"):
            include_flags.append(f"-std={c_config['standard']}")
    pkg.c_include_flags = include_flags

    build = pkg.document.get("build", {})
    if not isinstance(build, dict):
        pkg.link_args_output = []
        return
    raw_args = build.get("link-args", [])
    if isinstance(raw_args, str):
        raw_args = [raw_args]
    link_args: list[str] = []
    index = 0
    while index < len(raw_args):
        argument = str(raw_args[index])
        if argument in ("-I", "-isystem", "-iquote", "-include", "-L"):
            if index + 1 >= len(raw_args):
                link_args.append(argument)
                index += 1
                continue
            value = str(raw_args[index + 1])
            copied, _ = _export_copy_local_path(pkg, output, value)
            if argument in ("-I", "-isystem", "-iquote"):
                include_flags.extend([argument, copied or value])
            else:
                link_args.extend([argument, copied or value])
            index += 2
            continue
        if argument.startswith("-I") and len(argument) > 2:
            value = argument[2:]
            copied, _ = _export_copy_local_path(pkg, output, value)
            include_flags.extend(["-I", copied or value])
            index += 1
            continue
        if argument.startswith("-isystem") and len(argument) > len("-isystem"):
            value = argument[len("-isystem") :]
            copied, _ = _export_copy_local_path(pkg, output, value)
            include_flags.extend(["-isystem", copied or value])
            index += 1
            continue
        if argument.startswith("-L") and len(argument) > 2:
            value = argument[2:]
            copied, _ = _export_copy_local_path(pkg, output, value)
            link_args.append("-L" + (copied or value))
            index += 1
            continue
        if argument.startswith("-"):
            link_args.append(argument)
            index += 1
            continue
        copied, is_c_source = _export_copy_local_path(pkg, output, argument)
        if copied is None:
            link_args.append(argument)
        elif is_c_source:
            pkg.c_sources.append(copied)
        else:
            link_args.append(copied)
        index += 1
    sources = build.get("sources", [])
    if isinstance(sources, str):
        sources = [sources]
    for entry in sources:
        value = str(entry)
        copied, is_c_source = _export_copy_local_path(pkg, output, value)
        if copied is None or not is_c_source:
            raise SystemExit(
                f"pllvm: [build].sources entry '{value}' is not a local C source"
            )
        if copied not in pkg.c_sources:
            pkg.c_sources.append(copied)
    pkg.c_include_flags = include_flags
    pkg.link_args_output = link_args


def _export_copy_data_files(pkg: ExportPackage, output: Path) -> None:
    """Copy [export] data files and directories to the exported tree root."""
    table = pkg.document.get("export", {})
    if not isinstance(table, dict):
        return
    for key in ("files", "directories"):
        entries = table.get(key, [])
        if isinstance(entries, str):
            entries = [entries]
        for entry in entries:
            value = str(entry)
            source = Path(value)
            candidate = source if source.is_absolute() else pkg.root / source
            try:
                resolved = candidate.resolve()
                package_root = pkg.root.resolve()
            except OSError:
                raise SystemExit(
                    f"pllvm: [export].{key} entry '{value}' does not exist"
                ) from None
            if (
                resolved == package_root
                or package_root not in resolved.parents
                or not candidate.exists()
            ):
                raise SystemExit(
                    f"pllvm: [export].{key} entry '{value}' is not a local path"
                )
            relative = resolved.relative_to(package_root)
            destination = output / relative
            if key == "files":
                if not candidate.is_file():
                    raise SystemExit(
                        f"pllvm: [export].files entry '{value}' is not a file"
                    )
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(candidate, destination)
            else:
                if not candidate.is_dir():
                    raise SystemExit(
                        f"pllvm: [export].directories entry '{value}' "
                        "is not a directory"
                    )
                destination.mkdir(parents=True, exist_ok=True)
                shutil.copytree(candidate, destination, dirs_exist_ok=True)


def _export_copy_pgo_profile(pkg: ExportPackage, output: Path) -> None:
    pgo_mode = pkg.profile_config.get("pgo")
    pgo_kind = str(pkg.profile_config.get("pgo-kind", "ir"))
    if pgo_mode not in ("use", "sample") and pgo_kind != "sample":
        return
    value = pkg.profile_config.get("pgo-profile")
    if value is None:
        raise SystemExit(f"pllvm: package '{pkg.name}' enables PGO without pgo-profile")
    source = Path(str(value))
    if not source.is_absolute():
        source = pkg.root / source
    if not source.is_file():
        raise SystemExit(f"pllvm: PGO profile '{source}' does not exist")
    destination = output / "profiles" / pkg.dirname / source.name
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)
    pkg.pgo_profile_rel = f"profiles/{pkg.dirname}/{source.name}"


def _export_make_flags(
    pkg: ExportPackage, closure: list[ExportPackage], target: str | None = None
) -> tuple[list[str], list[str], list[str], list[str]]:
    cflags: list[str] = []
    ldflags: list[str] = []
    ldlibs: list[str] = []
    if target:
        target_flag = f"--target={target}"
        cflags.append(target_flag)
        ldflags.append(target_flag)
    profile_config = pkg.profile_config
    opt_level = profile_config.get("opt-level")
    if opt_level is not None:
        cflags.append(f"-O{opt_level}")
    debug = profile_config.get("debug")
    if debug is True or debug == "full":
        cflags.append("-g")
    elif debug in ("line-tables", "line-tables-only"):
        cflags.append("-gline-tables-only")
    if str(profile_config.get("debug-info-format", "dwarf")) == "codeview":
        cflags.append("-gcodeview")
    lto = profile_config.get("lto")
    if lto:
        value = str(lto)
        flag = "-flto=thin" if value == "thin" else "-flto"
        cflags.append(flag)
        ldflags.append(flag)
    pgo_mode = profile_config.get("pgo")
    pgo_kind = str(profile_config.get("pgo-kind", "ir"))
    if pgo_mode == "generate":
        flag = (
            "-fcs-profile-generate"
            if pgo_kind in ("cs", "context", "context-sensitive")
            else "-fprofile-generate"
        )
        cflags.append(flag)
        ldflags.extend([flag, "-no-pie"])
    elif pgo_mode in ("use", "sample"):
        if pkg.pgo_profile_rel is None:
            raise SystemExit(
                f"pllvm: package '{pkg.name}' enables PGO without pgo-profile"
            )
        if pgo_mode == "sample" or pgo_kind == "sample":
            cflags.append(f"-fprofile-sample-use={pkg.pgo_profile_rel}")
        else:
            cflags.append(f"-fprofile-use={pkg.pgo_profile_rel}")
    strip = profile_config.get("strip")
    if strip and str(strip).lower() not in ("false", "none", "debug"):
        ldflags.append("-s")
    search_flags: list[str] = []
    library_flags: list[str] = []
    link_args: list[str] = []
    for current in closure:
        for flag in current.link_search_flags:
            if flag not in search_flags:
                search_flags.append(flag)
        build = current.document.get("build", {})
        if not isinstance(build, dict):
            continue
        libraries = build.get("libs", [])
        if isinstance(libraries, str):
            libraries = [libraries]
        for library in libraries:
            flag = f"-l{library}"
            if flag not in library_flags:
                library_flags.append(flag)
        link_args.extend(current.link_args_output)
    ldlibs.extend(search_flags)
    ldlibs.extend(library_flags)
    ldlibs.extend(link_args)
    return cflags, list(pkg.c_include_flags), ldflags, ldlibs


def _export_prepare_dir(path: Path, force: bool) -> None:
    if path.is_symlink():
        raise SystemExit(f"pllvm: refusing to export into symbolic link '{path}'")
    resolved = path.resolve()
    current = Path.cwd().resolve()
    if resolved == Path("/").resolve() or resolved == Path.home().resolve():
        raise SystemExit(f"pllvm: refusing to export into '{path}'")
    if resolved == current or resolved in current.parents:
        raise SystemExit(
            "pllvm: refusing to export into the current directory or its parent"
        )
    if (path / MANIFEST).exists():
        raise SystemExit(f"pllvm: refusing to replace package directory '{path}'")
    if path.exists():
        if not path.is_dir():
            raise SystemExit(f"pllvm: export path '{path}' is not a directory")
        entries = list(path.iterdir())
        marker = path / EXPORT_MARKER
        if entries and not marker.exists() and not force:
            raise SystemExit(
                f"pllvm: export directory '{path}' is not empty; "
                "use --force to replace it"
            )
        shutil.rmtree(path)
    path.mkdir(parents=True)
    (path / EXPORT_MARKER).write_text("pllvm export\n")


def _export_module_object(module: str) -> str:
    return f"build/{module}.o"


def _export_c_object(source: str) -> str:
    return f"build/{Path(source).with_suffix('.o').as_posix()}"


def _export_module_ir(module: str) -> str:
    return f"ir/{module}.ll"


def _export_write_makefile(
    output: Path,
    packages: list[ExportPackage],
    by_name: dict[str, ExportPackage],
    target: str | None = None,
) -> None:
    lines: list[str] = [
        "# Generated by pllvm export. Build with clang and make.",
        "# The .ll files are fully preprocessed LLVM IR; no pllvm is needed.",
        "",
        "CLANG ?= clang",
        "AR ?= ar",
        "TEST_ARGS ?=",
        "BENCH_ARGS ?=",
        "",
        ".DEFAULT_GOAL := all",
        ".PHONY: all bin tests benches examples test bench clean distclean help",
        "",
    ]
    for pkg in packages:
        cflags, cincludes, ldflags, ldlibs = _export_make_flags(
            pkg, _export_dep_closure(pkg, by_name), target
        )
        lines.append(f"# {pkg.name}")
        lines.append(f"CFLAGS_{pkg.var} := {' '.join(shlex.quote(f) for f in cflags)}")
        lines.append(
            f"CINCLUDES_{pkg.var} := {' '.join(shlex.quote(f) for f in cincludes)}"
        )
        lines.append(
            f"LDFLAGS_{pkg.var} := {' '.join(shlex.quote(f) for f in ldflags)}"
        )
        lines.append(f"LDLIBS_{pkg.var} := {' '.join(shlex.quote(f) for f in ldlibs)}")
    lines.append("")

    module_owner: dict[str, ExportPackage] = {}
    for pkg in packages:
        for module in pkg.modules:
            if module in module_owner:
                raise SystemExit(f"pllvm: duplicate exported module '{module}'")
            module_owner[module] = pkg

    for module, owner in module_owner.items():
        obj = _export_module_object(module)
        ir = _export_module_ir(module)
        info = owner.modules.get(module, {})
        settings = _module_codegen_settings(
            owner.document,
            owner.name,
            owner.root,
            Path(str(info.get("source", ""))),
            module,
        )
        extra = " ".join(
            shlex.quote(flag)
            for flag in _module_codegen_flags(settings, for_export=True)
        )
        extra = (" " + extra) if extra else ""
        lines.append(f"{obj}: {ir}")
        lines.append("\t@mkdir -p $(dir $@)")
        lines.append(f"\t$(CLANG) $(CFLAGS_{owner.var}){extra} -c $< -o $@")
        lines.append("")

    for pkg in packages:
        for source in pkg.c_sources:
            obj = _export_c_object(source)
            lines.append(f"{obj}: {source}")
            lines.append("\t@mkdir -p $(dir $@)")
            lines.append(
                f"\t$(CLANG) $(CFLAGS_{pkg.var}) $(CINCLUDES_{pkg.var}) -c $< -o $@"
            )
            lines.append("")

    def objects_for(pkg: ExportPackage, target: Target) -> list[str]:
        objects: list[str] = []
        module = pkg.target_modules[(target.kind, target.name)]
        objects.append(_export_module_object(module))
        for support in pkg.src_support:
            objects.append(_export_module_object(support))
        if target.kind == "test":
            support_modules = pkg.test_support
        elif target.kind == "bench":
            support_modules = pkg.bench_support
        elif target.kind == "example":
            support_modules = pkg.example_support
        else:
            support_modules = []
        for support in support_modules:
            objects.append(_export_module_object(support))
        if target.kind != "lib" and pkg.lib_module is not None:
            objects.append(_export_module_object(pkg.lib_module))
        for dependency in _export_dep_closure(pkg, by_name)[1:]:
            if dependency.lib_module is not None:
                objects.append(_export_module_object(dependency.lib_module))
            for support in dependency.src_support:
                objects.append(_export_module_object(support))
        for current in _export_dep_closure(pkg, by_name):
            for source in current.c_sources:
                objects.append(_export_c_object(source))
        unique: list[str] = []
        for obj in objects:
            if obj not in unique:
                unique.append(obj)
        return unique

    all_libs: list[str] = []
    all_bins: list[str] = []
    all_tests: list[str] = []
    all_benches: list[str] = []
    all_examples: list[str] = []

    for pkg in packages:
        if pkg.lib is not None:
            archive = f"lib/{pkg.dirname}/lib{pkg.lib.name}.a"
            objects = objects_for(pkg, pkg.lib)
            lines.append(f"{archive}: {' '.join(objects)}")
            lines.append("\t@mkdir -p $(dir $@)")
            lines.append("\t$(AR) rcs $@ $^")
            lines.append("")
            all_libs.append(archive)
        for target in pkg.bins:
            target_output = f"bin/{pkg.dirname}/{target.name}"
            objects = objects_for(pkg, target)
            lines.append(f"{target_output}: {' '.join(objects)}")
            lines.append("\t@mkdir -p $(dir $@)")
            lines.append(
                f"\t$(CLANG) $(LDFLAGS_{pkg.var}) $^ -o $@ $(LDLIBS_{pkg.var})"
            )
            lines.append("")
            all_bins.append(target_output)
        for kind, targets, collection in (
            ("tests", pkg.tests, all_tests),
            ("benches", pkg.benches, all_benches),
            ("examples", pkg.examples, all_examples),
        ):
            for target in targets:
                target_output = f"bin/{pkg.dirname}/{kind}/{target.name}"
                objects = objects_for(pkg, target)
                lines.append(f"{target_output}: {' '.join(objects)}")
                lines.append("\t@mkdir -p $(dir $@)")
                lines.append(
                    f"\t$(CLANG) $(LDFLAGS_{pkg.var}) $^ -o $@ $(LDLIBS_{pkg.var})"
                )
                lines.append("")
                collection.append(target_output)

    all_targets = all_libs + all_bins + all_tests + all_benches + all_examples
    lines.append(f"all: {' '.join(all_targets)}")
    lines.append("")
    lines.append(f"bin: {' '.join(all_libs + all_bins)}")
    lines.append("")
    lines.append(f"tests: {' '.join(all_tests)}")
    lines.append("")
    lines.append(f"benches: {' '.join(all_benches)}")
    lines.append("")
    lines.append(f"examples: {' '.join(all_examples)}")
    lines.append("")
    lines.append(f"test: {' '.join(all_tests)}")
    lines.append("\t@set -e; for t in $^ ; do \\")
    lines.append('\t\techo "RUN $$t"; ./$$t $(TEST_ARGS); \\')
    lines.append("\tdone")
    lines.append("")
    lines.append(f"bench: {' '.join(all_benches)}")
    lines.append("\t@set -e; for t in $^ ; do \\")
    lines.append('\t\techo "RUN $$t"; ./$$t $(BENCH_ARGS); \\')
    lines.append("\tdone")
    lines.append("")
    lines.append("clean:")
    lines.append("\trm -rf build bin lib")
    lines.append("")
    lines.append("distclean: clean")
    lines.append("\trm -rf ir include profiles native")
    lines.append("")
    lines.append("help:")
    lines.append('\t@echo "make        build everything"')
    lines.append('\t@echo "make bin    build libraries and binaries"')
    lines.append('\t@echo "make test   build and run tests"')
    lines.append('\t@echo "make bench  build and run benchmarks"')
    lines.append('\t@echo "make clean  remove build artifacts"')
    lines.append("")
    (output / "Makefile").write_text("\n".join(lines))


def _export_write_readme(
    output: Path, packages: list[ExportPackage], profile: str, target: str | None
) -> None:
    names = ", ".join(pkg.name for pkg in packages)
    target_text = target or "host"
    text = f"""# Exported pllvm project

This directory was generated by `pllvm export` for profile `{profile}` and
target `{target_text}`. It contains fully preprocessed LLVM IR (`.ll`) and a
Makefile. Neither pllvm nor the pllvm package tool is needed to build it; only
`clang` (and `ar` for library archives) plus `make`.

Packages: {names}

```sh
make            # build libraries, binaries, tests, benches, and examples
make bin        # build libraries and binaries
make tests      # build tests
make benches    # build benchmarks
make examples   # build examples
make test       # build and run tests
make bench      # build and run benchmarks
make clean      # remove build/, bin/, and lib/
make distclean  # also remove ir/, include/, profiles/, and native/
```

`CLANG` and `AR` can be overridden:

```sh
make CLANG=clang-24 AR=llvm-ar-24
```

The profile's optimization, debug, LTO, PGO, and strip settings are baked into
the generated Makefile. The `.ll` files contain the target triple, data layout,
CPU and feature attributes. When the tree was exported for a specific target,
the Makefile passes that triple to clang; cross-linking still needs the target
toolchain and sysroot.
"""
    (output / "README.md").write_text(text)


def _export_rewrite_source_filename(ll: Path, source: Path, pkg: ExportPackage) -> None:
    try:
        relative = source.relative_to(pkg.root)
    except ValueError:
        relative = Path(source.name)
    replacement = f"packages/{pkg.dirname}/{relative}"
    text = ll.read_text()
    old = f'source_filename = "{source}"'
    if old in text:
        ll.write_text(text.replace(old, f'source_filename = "{replacement}"', 1))


def command_export(args: argparse.Namespace) -> int:
    start = Path.cwd()
    workspace, members = workspace_selection(start, args)
    if workspace is None:
        root = find_manifest(start).parent
        members = [root]
    members = [member.resolve() for member in members]
    if not members:
        raise SystemExit("pllvm: no package selected for export")
    if workspace is not None:
        union = _workspace_lock_document(workspace)
        patches = union.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        lock_root = workspace
        lock_document = union
    else:
        root = members[0]
        document = load_manifest(root / MANIFEST)
        patches = document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        lock_root = root
        lock_document = document
    offline = bool(getattr(args, "offline", False))
    fetch_dependency_graph(lock_root, lock_document, patches, offline)
    ensure_lock(lock_root, lock_document, offline)
    if workspace is not None:
        plans = plan_workspace_features(
            members,
            patches,
            offline,
            getattr(args, "features", None),
            bool(getattr(args, "all_features", False)),
            bool(getattr(args, "no_default_features", False)),
        )
    else:
        plans = plan_feature_graph(
            members[0],
            lock_document,
            patches,
            offline,
            getattr(args, "features", None),
            bool(getattr(args, "all_features", False)),
            bool(getattr(args, "no_default_features", False)),
        )
    profile = getattr(args, "profile", None) or (
        "release" if getattr(args, "release", False) else "dev"
    )
    roots = set(members)
    packages_by_root: dict[Path, ExportPackage] = {}
    by_name: dict[str, ExportPackage] = {}
    queue = list(members)
    while queue:
        root = queue.pop(0).resolve()
        if root in packages_by_root:
            continue
        document = load_manifest(root / MANIFEST)
        validate_manifest(document, root)
        name = str(document.get("package", {}).get("name", root.name))
        selection = plans.get(root)
        if selection is None:
            selection = resolve_features(
                document,
                getattr(args, "features", None),
                bool(getattr(args, "all_features", False)),
                bool(getattr(args, "no_default_features", False)),
            )
        package_workspace = workspace_root_for_package(root)
        package_workspace_document = (
            load_manifest(package_workspace / MANIFEST)
            if package_workspace is not None
            else None
        )
        profile_config = resolve_profile(
            document, profile, name, package_workspace_document
        )
        full = root in roots
        pkg = _collect_export_package(
            root,
            document,
            name,
            profile_config,
            selection,
            full,
            offline,
            patches,
        )
        packages_by_root[root] = pkg
        if name in by_name:
            raise SystemExit(
                f"pllvm: package '{name}' resolves to both "
                f"'{by_name[name].root}' and '{root}'"
            )
        by_name[name] = pkg
        queue.extend(pkg.dep_roots)
    packages = list(packages_by_root.values())

    output_arg = getattr(args, "output", None)
    output = Path(output_arg) if output_arg else Path("export") / profile
    _export_prepare_dir(output, bool(getattr(args, "force", False)))

    used_dirs: set[str] = set()
    for index, pkg in enumerate(packages):
        pkg.var = f"pkg{index}"
        safe = re.sub(r"[^A-Za-z0-9_.-]", "_", pkg.name)
        if not safe:
            safe = f"pkg{index}"
        candidate = safe
        suffix = 1
        while candidate in used_dirs:
            suffix += 1
            candidate = f"{safe}_{suffix}"
        used_dirs.add(candidate)
        pkg.dirname = candidate
    for pkg in packages:
        _export_copy_build_inputs(pkg, output)
        _export_copy_data_files(pkg, output)
        _export_copy_pgo_profile(pkg, output)
        _export_copy_link_search(pkg, output)

    jobs = getattr(args, "jobs", None) or min(32, os.cpu_count() or 1)
    api_root = output / ".api"
    failures: list[tuple[str, subprocess.CompletedProcess[str]]] = []

    def emit(task):
        pkg, module, info, flags, include, interface = task
        ll = output / _export_module_ir(module)
        ll.parent.mkdir(parents=True, exist_ok=True)
        command = [
            compiler(),
            str(info["source"]),
            "--module-path",
            module,
            "--emit-llvm-text",
            "-o",
            str(ll),
            "--emit-header-dir",
            str(include),
            *flags,
        ]
        if interface is not None:
            interface.parent.mkdir(parents=True, exist_ok=True)
            command.extend(["--emit-interface", str(interface)])
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0:
            return module, result
        _export_rewrite_source_filename(ll, info["source"], pkg)
        return module, None

    def run_tasks(tasks) -> bool:
        if not tasks:
            return True
        failed = False
        with concurrent.futures.ThreadPoolExecutor(
            max_workers=max(1, min(int(jobs), len(tasks)))
        ) as executor:
            for module, result in executor.map(emit, tasks):
                if result is None:
                    print(f"exported {module}", flush=True)
                else:
                    failures.append((module, result))
                    failed = True
        return not failed

    for pkg in _export_package_order(packages, by_name):
        api_dir = api_root / pkg.dirname
        (api_dir / "src").mkdir(parents=True, exist_ok=True)
        pkg.api_dir = api_dir
        include = output / "include" / pkg.dirname
        include.mkdir(parents=True, exist_ok=True)
        source_flags = _export_compiler_flags(
            pkg, packages, args, profile, own_mode="source"
        )
        definitions = []
        targets = []
        for module, info in pkg.modules.items():
            if info["role"] in ("lib", "src-support"):
                interface = None
                if info["role"] == "lib":
                    interface = api_dir / "src" / "lib.plli"
                else:
                    relative = module.removeprefix(pkg.name + ".")
                    interface = api_dir / "src" / (relative.replace(".", "/") + ".plli")
                definitions.append(
                    (pkg, module, info, source_flags, include, interface)
                )
            else:
                targets.append((pkg, module, info, include))
        if not run_tasks(definitions):
            break
        if pkg.lib_module is not None:
            library_interface = api_dir / "src" / "lib.plli"
            if library_interface.exists():
                shutil.copy2(library_interface, api_dir / "src" / f"{pkg.name}.plli")
                shutil.copy2(library_interface, api_dir / "lib.plli")
        has_api = any((api_dir / "src").iterdir())
        target_flags = source_flags
        if has_api:
            target_flags = _export_compiler_flags(
                pkg, packages, args, profile, own_mode="api"
            )
        tasks = [
            (pkg, module, info, target_flags, task_include, None)
            for pkg, module, info, task_include in targets
        ]
        if not run_tasks(tasks):
            break

    if failures:
        for module, result in failures:
            if result.stdout:
                sys.stderr.write(result.stdout)
            if result.stderr:
                sys.stderr.write(result.stderr)
            sys.stderr.write(f"pllvm: failed to export module '{module}'\n")
        return 1
    shutil.rmtree(api_root, ignore_errors=True)
    _export_write_makefile(output, packages, by_name, getattr(args, "target", None))
    _export_write_readme(output, packages, profile, getattr(args, "target", None))
    print(
        f"exported {sum(len(pkg.modules) for pkg in packages)} modules "
        f"from {len(packages)} package(s) to {output}",
        flush=True,
    )
    print(f"build with: make -C {output}", flush=True)
    return 0


def command_run(args: argparse.Namespace) -> int:
    workspace, members = workspace_selection(Path.cwd(), args)
    if workspace is not None:
        if len(members) != 1:
            raise SystemExit("pllvm: select one package with -p to run a binary")
        root = members[0]
        manifest_path = root / MANIFEST
    else:
        manifest_path = find_manifest(Path.cwd())
        root = manifest_path.parent
    document = load_manifest(manifest_path)
    build_args = argparse.Namespace(
        command="run",
        release=args.release,
        profile=args.profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        bin=None if args.example else args.bin,
        bins=False,
        lib=False,
        tests=False,
        benches=False,
        examples=bool(args.example),
        example=args.example,
        all_targets=False,
        check=False,
        features=args.features,
        all_features=args.all_features,
        no_default_features=args.no_default_features,
        test_name=None,
        bench_name=None,
        build_state=BuildState(),
        package=getattr(args, "package", []),
        workspace=getattr(args, "workspace", False),
        single_package=False,
        remark_options=_remark_options(args),
    )
    if command_build(build_args) != 0:
        return 1
    package_name = str(document.get("package", {}).get("name", root.name))
    profile = args.profile or ("release" if args.release else "dev")
    if args.example:
        name = args.example
        binary = host_executable(
            package_output_dir(root, profile, args.target) / "examples" / name
        )
    else:
        bins = [
            target.name for target in collect_targets(document, root, kinds=("bin",))
        ]
        default_run = document.get("package", {}).get("default-run")
        if args.bin:
            name = args.bin
        elif default_run:
            name = str(default_run)
        elif bins:
            name = package_name if package_name in bins else bins[0]
        else:
            name = package_name
        binary = host_executable(package_output_dir(root, profile, args.target) / name)
    if not binary.exists():
        raise SystemExit(f"pllvm: binary '{binary}' was not built")
    run_args = list(args.args)
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    environment = os.environ.copy()
    pgo_output = None
    build_json = package_output_dir(root, profile, args.target) / "build.json"
    if build_json.exists():
        try:
            metadata = json.loads(build_json.read_text())
        except (OSError, ValueError):
            metadata = {}
        if isinstance(metadata, dict):
            pgo_output = metadata.get("pgo-output")
    if not pgo_output:
        resolved = resolve_profile(document, profile, package_name)
        pgo_output = resolved.get("pgo-output")
    if pgo_output:
        output = Path(str(pgo_output))
        if not output.is_absolute():
            output = root / output
        output.mkdir(parents=True, exist_ok=True)
        environment.setdefault("LLVM_PROFILE_FILE", str(output / "default-%p.profraw"))
    return subprocess.run([str(binary), *run_args], env=environment).returncode


def _run_target_command(args: argparse.Namespace, kind: str) -> int:
    workspace, members = workspace_selection(Path.cwd(), args)
    if workspace is None:
        members = [find_manifest(Path.cwd()).parent]
    default_profile = "bench" if kind == "bench" and not args.release else None
    build_args = argparse.Namespace(
        command="build",
        release=args.release,
        profile=args.profile or default_profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        bin=None,
        bins=False,
        lib=True,
        tests=(kind == "test"),
        benches=(kind == "bench"),
        examples=False,
        example=None,
        all_targets=False,
        check=False,
        features=args.features,
        all_features=args.all_features,
        no_default_features=args.no_default_features,
        test_name=args.name if kind == "test" else None,
        bench_name=args.name if kind == "bench" else None,
        build_state=BuildState(),
        package=getattr(args, "package", []),
        workspace=getattr(args, "workspace", False),
        single_package=False,
        remark_options=_remark_options(args),
    )
    if command_build(build_args) != 0:
        return 1
    if getattr(args, "no_run", False):
        return 0
    name = getattr(args, "name", None)
    profile = args.profile or default_profile or ("release" if args.release else "dev")
    run_args = list(args.args)
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    any_target = False
    selected_members = members or []
    for package_root in selected_members:
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            continue
        document = load_manifest(manifest_path)
        selected = [
            target
            for target in collect_targets(document, package_root, kinds=(kind,))
            if name is None or target.name == name
        ]
        if name and not selected:
            continue
        for target in selected:
            binary = target_output_path(
                package_output_dir(package_root, profile, args.target), target
            )
            if not binary.exists():
                continue
            any_target = True
            print(f"running {target.name}", flush=True)
            if getattr(args, "verbose", False):
                print(f"  binary: {binary}")
                print(f"  command: {binary} {' '.join(run_args)}")
            result = subprocess.run([str(binary), *run_args])
            if result.returncode != 0:
                if getattr(args, "verbose", False):
                    print(
                        f"{kind} '{target.name}' exited with "
                        f"status {result.returncode}",
                        flush=True,
                    )
                return result.returncode
    if name and not any_target:
        raise SystemExit(f"pllvm: no {kind} target named '{name}'")
    return 0


def command_test(args: argparse.Namespace) -> int:
    return _run_target_command(args, "test")


def command_bench(args: argparse.Namespace) -> int:
    return _run_target_command(args, "bench")


def command_check(args: argparse.Namespace) -> int:
    check_file = getattr(args, "file", None)
    root_override = None
    if check_file:
        check_file = str(Path(check_file).resolve())
        root_override = find_manifest(Path(check_file).parent).parent
    build_args = argparse.Namespace(
        command="check",
        check=True,
        release=args.release,
        profile=args.profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        bin=args.bin,
        bins=args.bins,
        lib=args.lib,
        tests=args.tests,
        benches=args.benches,
        examples=args.examples,
        example=None,
        all_targets=args.all_targets,
        features=args.features,
        all_features=args.all_features,
        no_default_features=args.no_default_features,
        test_name=None,
        bench_name=None,
        build_state=BuildState(),
        package=getattr(args, "package", []),
        workspace=getattr(args, "workspace", False),
        single_package=bool(check_file),
        check_files=[check_file] if check_file else [],
        emit_llvm_text=False,
        root=root_override,
    )
    return command_build(build_args)


def _package_id(document, root: Path) -> str:
    package = document.get("package", {})
    name = str(package.get("name", root.name))
    version = str(package.get("version", "0.0.0"))
    return f"{name} {version} (path+file://{root})"


def _cargo_target_kind(kind: str) -> str:
    return "lib" if kind == "lib" else kind


def _metadata_target(target: Target) -> dict:
    return {
        "kind": ["lib"] if target.is_library else [target.kind],
        "crate_types": ["lib"] if target.is_library else ["bin"],
        "name": target.name,
        "src_path": str(target.source),
        "edition": None,
        "doc": True,
        "doctest": False,
        "test": True,
    }


def command_metadata(args: argparse.Namespace) -> int:
    if getattr(args, "format_version", 1) != 1:
        raise SystemExit("pllvm: only metadata format version 1 is supported")
    manifest_path = find_manifest(Path.cwd())
    start_root = manifest_path.parent.resolve()
    workspace = workspace_root_for_package(start_root)
    if workspace is not None:
        workspace_root = workspace
        document = load_manifest(workspace_root / MANIFEST)
        members = workspace_members(workspace_root, document)
        default_members = workspace_default_members(workspace_root, document)
    else:
        workspace_root = start_root
        document = load_manifest(manifest_path)
        members = [start_root]
        default_members = [start_root]

    packages: list[dict] = []
    package_documents: dict[Path, object] = {}
    ids: dict[Path, str] = {}
    queue = list(members)
    seen: set[Path] = set()
    while queue:
        package_root = queue.pop(0).resolve()
        if package_root in seen:
            continue
        seen.add(package_root)
        path = package_root / MANIFEST
        if not path.exists():
            continue
        package_document = load_manifest(path)
        package_documents[package_root] = package_document
        package = package_document.get("package", {})
        package_id = _package_id(package_document, package_root)
        ids[package_root] = package_id
        targets = [
            _metadata_target(target)
            for target in collect_targets(package_document, package_root)
        ]
        features = _feature_table(package_document)
        packages.append(
            {
                "name": str(package.get("name", package_root.name)),
                "version": str(package.get("version", "0.0.0")),
                "id": package_id,
                "license": package.get("license"),
                "license_file": package.get("license-file"),
                "description": package.get("description"),
                "source": None,
                "dependencies": [],
                "targets": targets,
                "features": features,
                "manifest_path": str(path),
                "metadata": None,
                "publish": None,
            }
        )
        if getattr(args, "no_deps", False):
            continue
        dependencies = package_document.get("dependencies", {})
        patches = package_document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        if not isinstance(dependencies, dict):
            continue
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if not isinstance(effective, dict):
                continue
            dependency_root = _dependency_root(
                package_root,
                str(name),
                effective,
                bool(getattr(args, "offline", False)),
            ).resolve()
            dep_manifest = dependency_root / MANIFEST
            if not dep_manifest.exists():
                continue
            queue.append(dependency_root)

    dependency_entries: dict[str, list[dict]] = {key: [] for key in ids.values()}
    nodes: dict[str, dict] = {}
    for package_root, package_id in ids.items():
        package_document = package_documents[package_root]
        selection = resolve_features(
            package_document,
            getattr(args, "features", None) if package_root == start_root else None,
            bool(getattr(args, "all_features", False))
            if package_root == start_root
            else False,
            bool(getattr(args, "no_default_features", False))
            if package_root == start_root
            else False,
        )
        nodes[package_id] = {
            "id": package_id,
            "dependencies": [],
            "deps": [],
            "features": sorted(selection.active),
        }
        if getattr(args, "no_deps", False):
            continue
        dependencies = package_document.get("dependencies", {})
        patches = package_document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        if not isinstance(dependencies, dict):
            continue
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if not isinstance(effective, dict):
                continue
            dependency_root = _dependency_root(
                package_root,
                str(name),
                effective,
                bool(getattr(args, "offline", False)),
            ).resolve()
            dependency_id = ids.get(dependency_root)
            if dependency_id is None:
                continue
            dependency_entries[package_id].append(
                {
                    "name": actual,
                    "source": None,
                    "req": "*",
                    "kind": None,
                    "rename": None if actual == str(name) else str(name),
                    "optional": bool(effective.get("optional", False)),
                    "uses_default_features": bool(
                        effective.get("default-features", True)
                    ),
                    "features": list(effective.get("features", [])),
                    "target": None,
                    "registry": None,
                }
            )
            nodes[package_id]["dependencies"].append(dependency_id)
            nodes[package_id]["deps"].append(
                {
                    "name": str(name),
                    "pkg": dependency_id,
                    "dep_kinds": [{"kind": None, "target": None}],
                }
            )
    for package in packages:
        package["dependencies"] = dependency_entries.get(package["id"], [])
    member_ids = [ids[member] for member in members if member in ids]
    default_ids = [ids[member] for member in default_members if member in ids]
    output = {
        "packages": packages,
        "workspace_members": member_ids,
        "workspace_default_members": default_ids,
        "resolve": {
            "nodes": list(nodes.values()),
            "root": default_ids[0] if default_ids else None,
        },
        "target_directory": str(workspace_root / "build"),
        "version": 1,
        "workspace_root": str(workspace_root),
        "metadata": None,
    }
    print(json.dumps(output, indent=2))
    return 0


def command_add(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    dependencies = document.setdefault("dependencies", tomlkit.table())
    table = tomlkit.inline_table()
    table["git"] = args.git
    table["tag"] = args.tag
    if getattr(args, "optional", False):
        table["optional"] = True
    dependencies[args.name] = table
    validate_manifest(document, manifest_path.parent)
    save_manifest(manifest_path, document)
    print(f"added dependency '{args.name}'")
    return 0


def command_remove(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    if args.name not in dependencies:
        raise SystemExit(f"pllvm: dependency '{args.name}' not found")
    del dependencies[args.name]
    save_manifest(manifest_path, document)
    print(f"removed dependency '{args.name}'")
    return 0


def command_tree(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    workspace = workspace_root_for_package(root)
    roots: list[Path] = []
    if workspace is not None:
        document = load_manifest(workspace / MANIFEST)
        roots = workspace_members(workspace, document)
        root = workspace
    else:
        roots = [root]
    visited: set[Path] = set()

    def visit(package_root: Path, package_document, depth: int) -> None:
        package = package_document.get("package", {})
        name = str(package.get("name", package_root.name))
        print(f"{'  ' * depth}{name} {package_root}")
        if package_root in visited:
            return
        visited.add(package_root)
        dependencies = package_document.get("dependencies", {})
        if not isinstance(dependencies, dict):
            return
        for dependency, spec in dependencies.items():
            if isinstance(spec, str):
                print(f"{'  ' * (depth + 1)}{dependency} {spec}")
                continue
            if not isinstance(spec, dict):
                continue
            if "path" in spec:
                dependency_root = (package_root / str(spec["path"])).resolve()
            elif "git" in spec:
                dependency_root = vendor_root(package_root) / "vendor" / dependency
                if spec.get("path"):
                    dependency_root = dependency_root / str(spec["path"])
            else:
                print(f"{'  ' * (depth + 1)}{dependency} {spec}")
                continue
            dependency_manifest = dependency_root / MANIFEST
            if dependency_manifest.exists():
                visit(dependency_root, load_manifest(dependency_manifest), depth + 1)
            else:
                print(f"{'  ' * (depth + 1)}{dependency} {dependency_root}")

    if workspace is not None:
        print(f"workspace {root}")
        for member in roots:
            visit(member, load_manifest(member / MANIFEST), 1)
    else:
        visit(root, load_manifest(manifest_path), 0)
    return 0


def command_clean(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    build = lock_root(manifest_path.parent) / "build"
    if build.exists() or build.is_symlink():
        _remove_path(build)
    print("removed build directory")
    return 0


def _vendor_manifest_path(root: Path) -> Path:
    return vendor_root(root) / "vendor" / ".pllvm-vendor.toml"


def _remove_path(path: Path) -> None:
    """Remove a file, symlink, or directory without following symlinks."""
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.exists():
        shutil.rmtree(path)


def _verify_vendor(root: Path) -> None:
    manifest_path = _vendor_manifest_path(root)
    lock = lock_root(root) / LOCKFILE
    if not manifest_path.exists():
        raise SystemExit(
            "pllvm: vendor directory has no .pllvm-vendor.toml; run 'pllvm vendor'"
        )
    document = load_manifest(manifest_path)
    expected = document.get("lock-sha256")
    if expected is not None and lock.exists():
        actual = hashlib.sha256(lock.read_bytes()).hexdigest()
        if str(expected) != actual:
            raise SystemExit(
                "pllvm: vendor directory is out of date with pllvm.lock; "
                "run 'pllvm vendor'"
            )
    entries = document.get("package", [])
    if isinstance(entries, dict):
        entries = [entries]
    if not isinstance(entries, list):
        return
    for entry in entries:
        if not isinstance(entry, dict):
            continue
        name = str(entry.get("name", ""))
        relative = str(entry.get("path", name))
        target = vendor_root(root) / "vendor" / relative
        if not target.exists():
            raise SystemExit(
                f"pllvm: vendored package '{name}' is missing at '{target}'; "
                "run 'pllvm vendor'"
            )
        commit = entry.get("commit")
        if commit and (target / ".git").is_dir():
            try:
                result = subprocess.run(
                    ["git", "-C", str(target), "rev-parse", "HEAD"],
                    capture_output=True,
                    text=True,
                    check=False,
                )
            except OSError as error:
                raise SystemExit(f"pllvm: cannot run git: {error}") from None
            if result.returncode != 0 or result.stdout.strip() != str(commit):
                raise SystemExit(
                    f"pllvm: vendored package '{name}' is not at commit "
                    f"'{commit}'; run 'pllvm vendor'"
                )
    print("vendor directory is up to date")


def command_vendor(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    if getattr(args, "check", False):
        _verify_vendor(root)
        return 0
    workspace = workspace_root_for_package(root)
    if workspace is not None:
        root = workspace
        document = _workspace_lock_document(workspace)
    else:
        document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    vendor = vendor_root(root) / "vendor"
    vendor.mkdir(exist_ok=True)
    entries = []
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if isinstance(spec, dict) and "path" in spec and "git" not in spec:
                source = (root / str(spec["path"])).resolve()
                if not source.is_dir():
                    raise SystemExit(
                        f"pllvm: path dependency '{name}' directory "
                        f"'{source}' does not exist"
                    )
                target = vendor / name
                resolved_target = target.resolve()
                if (
                    source == resolved_target
                    or source in resolved_target.parents
                    or resolved_target in source.parents
                ):
                    raise SystemExit(
                        f"pllvm: cannot vendor path dependency '{name}' from "
                        f"'{source}' because it overlaps the vendor directory"
                    )
                if target.exists() or target.is_symlink():
                    _remove_path(target)
                shutil.copytree(source, target)
                entries.append({"name": str(name), "path": str(name)})
                print(f"vendored {name} from {source}")
            elif isinstance(spec, dict) and "git" in spec:
                ensure_git_dependency(
                    str(name), spec, root, bool(getattr(args, "offline", False))
                )
                entry = {"name": str(name), "path": str(name)}
                commits = load_lock_commits(root)
                if str(name) in commits:
                    entry["commit"] = commits[str(name)]
                entries.append(entry)
                print(f"vendored {name} from {spec['git']}")
    status = command_lock(args)
    lock = lock_root(root) / LOCKFILE
    manifest = tomlkit.document()
    if lock.exists():
        manifest["lock-sha256"] = hashlib.sha256(lock.read_bytes()).hexdigest()
    packages = tomlkit.array()
    for entry in entries:
        table = tomlkit.inline_table()
        for key, value in entry.items():
            table[key] = value
        packages.append(table)
    manifest["package"] = packages
    _vendor_manifest_path(root).write_text(tomlkit.dumps(manifest))
    return status


def command_lock(args: argparse.Namespace, refresh: bool = False) -> int:
    update_name = getattr(args, "update_name", None)
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    write_lockfile(
        root, document, bool(getattr(args, "offline", False)), refresh, update_name
    )
    print(f"wrote {LOCKFILE}")
    return 0


def command_fetch(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    workspace = workspace_root_for_package(root)
    if workspace is not None:
        root = workspace
        document = _workspace_lock_document(workspace)
    else:
        document = load_manifest(manifest_path)
    entries = load_lock_entries(root)
    if entries:
        for name, entry in entries.items():
            if entry.get("source") != "git":
                continue
            spec = {
                key: entry[key]
                for key in ("git", "path", "rev", "tag", "branch")
                if key in entry
            }
            ensure_git_dependency(name, spec, root, args.offline)
    else:
        patches = document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        fetch_dependency_graph(root, document, patches, args.offline)
    if args.offline:
        print("offline: using vendored dependencies")
    return command_lock(args)


def command_update(args: argparse.Namespace) -> int:
    args.update_name = args.name
    return command_lock(args, refresh=True)


def _add_feature_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--features")
    parser.add_argument("--all-features", action="store_true")
    parser.add_argument("--no-default-features", action="store_true")


def _add_target_selection(
    parser: argparse.ArgumentParser, allow_select: bool = True
) -> None:
    if allow_select:
        parser.add_argument("--bin")
        parser.add_argument("--bins", action="store_true")
        parser.add_argument("--lib", action="store_true")
        parser.add_argument("--test", dest="test_name")
        parser.add_argument("--bench", "--bench-target", dest="bench_name")
        parser.add_argument("--example")
    else:
        for name, dest in (
            ("--bin", "bin"),
            ("--bins", "bins"),
            ("--lib", "lib"),
            ("--test", "test_name"),
            ("--bench", "bench_name"),
            ("--example", "example"),
        ):
            parser.add_argument(name, dest=dest, default=None)
    parser.add_argument("--tests", action="store_true")
    parser.add_argument("--benches", action="store_true")
    parser.add_argument("--examples", action="store_true")
    parser.add_argument("--all-targets", action="store_true")


def _append_remark_option(namespace: argparse.Namespace, option: str) -> None:
    options = getattr(namespace, "remark_options", None)
    if options is None:
        options = []
        namespace.remark_options = options
    options.append(option)


class _RemarkValueAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"{option_string}={values}")


class _RemarkGroupAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"-R{values}")


class _RemarkFlagAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, option_string)


class _RemarkFormatAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"-fsave-optimization-record={values}")


def _add_remark_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "-Rpass",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report transformations performed by matching passes",
    )
    parser.add_argument(
        "-Rpass-missed",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report transformations that were not performed",
    )
    parser.add_argument(
        "-Rpass-analysis",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report the analysis behind a transformation decision",
    )
    parser.add_argument(
        "-R",
        dest="remark_group",
        action=_RemarkGroupAction,
        metavar="<remark>",
        help="enable the specified remark group",
    )
    parser.add_argument(
        "-fsave-optimization-record",
        action=_RemarkFlagAction,
        nargs=0,
        help="write an optimization record",
    )
    parser.add_argument(
        "-fno-save-optimization-record",
        action=_RemarkFlagAction,
        nargs=0,
        help="disable an optimization record",
    )
    parser.add_argument(
        "-foptimization-record-file",
        action=_RemarkValueAction,
        metavar="<file>",
        help="write the optimization record to a specific file",
    )
    parser.add_argument(
        "-foptimization-record-passes",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="restrict the optimization record to matching passes",
    )
    parser.add_argument(
        "-fdiagnostics-show-hotness",
        action=_RemarkFlagAction,
        nargs=0,
        help="include profile hotness in remarks",
    )
    parser.add_argument(
        "-fno-diagnostics-show-hotness",
        action=_RemarkFlagAction,
        nargs=0,
        help="disable profile hotness in remarks",
    )
    parser.add_argument(
        "--save-optimization-record-format",
        action=_RemarkFormatAction,
        metavar="<format>",
        help=argparse.SUPPRESS,
    )


def _remark_options(args: argparse.Namespace) -> list[str]:
    return list(getattr(args, "remark_options", []) or [])


def _add_workspace_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("-p", "--package", action="append", default=[])
    parser.add_argument("--workspace", "--all", dest="workspace", action="store_true")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="pllvm")
    subcommands = parser.add_subparsers(dest="command", required=True)
    new = subcommands.add_parser("new", help="create a package")
    new.add_argument("path")
    new.add_argument("--name")
    new.add_argument("--lib", action="store_true", dest="new_lib")
    new.add_argument("--bin", action="store_true", dest="new_bin")
    new.add_argument("--vcs", choices=["none"], default="none")
    new.set_defaults(func=command_new, lib=False)
    build = subcommands.add_parser("build", help="build the current package")
    build.add_argument("--release", action="store_true")
    build.add_argument("--profile")
    build.add_argument("-j", "--jobs", type=int)
    build.add_argument("--target")
    build.add_argument("--python")
    build.add_argument("--offline", action="store_true")
    build.add_argument(
        "--emit-llvm-text",
        action="store_true",
        help="write LLVM IR text for each selected target instead of linking",
    )
    _add_target_selection(build)
    _add_feature_options(build)
    _add_workspace_options(build)
    _add_remark_options(build)
    build.set_defaults(func=command_build, check=False)
    export = subcommands.add_parser(
        "export", help="export the package as LLVM IR and a Makefile"
    )
    export.add_argument("--release", action="store_true")
    export.add_argument("--profile")
    export.add_argument("-j", "--jobs", type=int)
    export.add_argument("--target")
    export.add_argument("--python")
    export.add_argument("--offline", action="store_true")
    export.add_argument("-o", "--output")
    export.add_argument("--force", action="store_true")
    _add_feature_options(export)
    _add_workspace_options(export)
    export.set_defaults(func=command_export)
    check = subcommands.add_parser("check", help="type-check the package")
    check.add_argument("file", nargs="?")
    check.add_argument("--release", action="store_true")
    check.add_argument("--profile")
    check.add_argument("-j", "--jobs", type=int)
    check.add_argument("--target")
    check.add_argument("--python")
    check.add_argument("--offline", action="store_true")
    _add_target_selection(check)
    _add_feature_options(check)
    _add_workspace_options(check)
    check.set_defaults(func=command_check)
    run = subcommands.add_parser("run", help="build and run the package")
    run.add_argument("--release", action="store_true")
    run.add_argument("--profile")
    run.add_argument("-j", "--jobs", type=int)
    run.add_argument("--target")
    run.add_argument("--bin")
    run.add_argument("--example")
    run.add_argument("--python")
    run.add_argument("--offline", action="store_true")
    _add_feature_options(run)
    _add_workspace_options(run)
    _add_remark_options(run)
    run.add_argument("args", nargs=argparse.REMAINDER)
    run.set_defaults(func=command_run)
    test = subcommands.add_parser("test", help="build and run tests")
    test.add_argument("name", nargs="?")
    test.add_argument("--release", action="store_true")
    test.add_argument("--profile")
    test.add_argument("-j", "--jobs", type=int)
    test.add_argument("--target")
    test.add_argument("--python")
    test.add_argument("--offline", action="store_true")
    test.add_argument("--no-run", action="store_true")
    test.add_argument("-v", "--verbose", action="store_true")
    _add_feature_options(test)
    _add_workspace_options(test)
    _add_remark_options(test)
    test.add_argument("args", nargs=argparse.REMAINDER)
    test.set_defaults(func=command_test)
    bench = subcommands.add_parser("bench", help="build and run benchmarks")
    bench.add_argument("name", nargs="?")
    bench.add_argument("--release", action="store_true")
    bench.add_argument("--profile")
    bench.add_argument("-j", "--jobs", type=int)
    bench.add_argument("--target")
    bench.add_argument("--python")
    bench.add_argument("--offline", action="store_true")
    bench.add_argument("--no-run", action="store_true")
    _add_feature_options(bench)
    _add_workspace_options(bench)
    _add_remark_options(bench)
    bench.add_argument("args", nargs=argparse.REMAINDER)
    bench.set_defaults(func=command_bench)
    metadata = subcommands.add_parser("metadata", help="print package metadata as JSON")
    metadata.add_argument("--no-deps", action="store_true")
    metadata.add_argument("--format-version", type=int, default=1)
    metadata.add_argument("--offline", action="store_true")
    _add_feature_options(metadata)
    _add_workspace_options(metadata)
    metadata.set_defaults(func=command_metadata)
    add = subcommands.add_parser("add", help="add a git dependency pinned to a tag")
    add.add_argument("name")
    add.add_argument("--git", required=True)
    add.add_argument("--tag", required=True)
    add.add_argument("--optional", action="store_true")
    add.set_defaults(func=command_add)
    remove = subcommands.add_parser("remove", help="remove a dependency")
    remove.add_argument("name")
    remove.set_defaults(func=command_remove)
    tree = subcommands.add_parser("tree", help="print the dependency tree")
    tree.set_defaults(func=command_tree)
    clean = subcommands.add_parser("clean", help="remove build artifacts")
    clean.set_defaults(func=command_clean)
    vendor = subcommands.add_parser("vendor", help="vendor dependencies")
    vendor.add_argument("--offline", action="store_true")
    vendor.add_argument("--check", action="store_true")
    vendor.set_defaults(func=command_vendor)
    fetch = subcommands.add_parser("fetch", help="fetch dependencies")
    fetch.add_argument("--offline", action="store_true")
    fetch.set_defaults(func=command_fetch)
    update = subcommands.add_parser("update", help="update the lockfile")
    update.add_argument("name", nargs="?")
    update.add_argument("--offline", action="store_true")
    update.set_defaults(func=command_update)
    return parser


def _normalize_remark_arguments(argv: list[str]) -> list[str]:
    normalized: list[str] = []
    for index, argument in enumerate(argv):
        if argument == "--":
            normalized.extend(argv[index:])
            break
        if argument.startswith("-fsave-optimization-record="):
            normalized.append(
                "--save-optimization-record-format=" + argument.split("=", 1)[1]
            )
        else:
            normalized.append(argument)
    return normalized


def main(argv: list[str] | None = None) -> int:
    if argv is None:
        argv = sys.argv[1:]
    parser = build_parser()
    args = parser.parse_args(_normalize_remark_arguments(list(argv)))
    return args.func(args)
