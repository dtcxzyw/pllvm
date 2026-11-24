"""Command-line package tool. Manifest edits use tomlkit."""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

import tomlkit

MANIFEST = "pllvm.toml"
LOCKFILE = "pllvm.lock"


def compiler() -> str:
    return os.environ.get("PLLVM_COMPILER", "pllvm")


def find_manifest(start: Path) -> Path:
    current = start.resolve()
    while True:
        candidate = current / MANIFEST
        if candidate.exists():
            return candidate
        if current.parent == current:
            raise SystemExit("pllvm: no pllvm.toml found")
        current = current.parent


def load_manifest(path: Path) -> tomlkit.TOMLDocument:
    return tomlkit.parse(path.read_text())


def save_manifest(path: Path, document: tomlkit.TOMLDocument) -> None:
    path.write_text(tomlkit.dumps(document))


def command_new(args: argparse.Namespace) -> int:
    root = Path(args.path)
    if root.exists() and any(root.iterdir()):
        raise SystemExit(f"pllvm: '{root}' already exists and is not empty")
    (root / "src").mkdir(parents=True, exist_ok=True)
    name = args.name or root.name
    is_lib = args.lib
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
        source_path.write_text(
            "define i32 @answer() {\n"
            "entry:\n"
            "  ret i32 42\n"
            "}\n"
        )
    else:
        source_path.write_text(
            "declare i32 @puts(ptr)\n"
            "\n"
            "@msg = constant [14 x i8] c\"hello, world\\00\"\n"
            "\n"
            "define i32 @main() {\n"
            "entry:\n"
            "  %p = getelementptr [14 x i8], ptr @msg, i64 0, i64 0\n"
            "  %r = call i32 @puts(ptr %p)\n"
            "  ret i32 0\n"
            "}\n"
        )
    print(f"created {root} ({'library' if is_lib else 'binary'} '{name}')")
    return 0


def load_lock_commits(root: Path) -> dict[str, str]:
    lock_path = root / LOCKFILE
    if not lock_path.exists():
        return {}
    document = tomlkit.parse(lock_path.read_text())
    commits: dict[str, str] = {}
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    for entry in packages:
        if isinstance(entry, dict) and "name" in entry and "commit" in entry:
            commits[str(entry["name"])] = str(entry["commit"])
    return commits


def package_output_dir(root: Path, profile: str, target: str | None) -> Path:
    directory = root / "build" / profile
    if target:
        safe = "".join(
            character if character.isalnum() or character in "-_." else "_"
            for character in target
        )
        directory = directory / safe
    return directory


def _dependency_search_roots(document: tomlkit.TOMLDocument,
                             root: Path) -> list[Path]:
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
            candidate = root / "vendor" / str(name)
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


def _hash_dependency_tree(digest, manifest_path: Path,
                          stack: tuple[Path, ...]) -> None:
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
            candidate = root / "vendor" / str(name)
            if effective.get("path"):
                candidate = candidate / str(effective["path"])
            if candidate.exists():
                child = candidate.resolve()
        if child is not None:
            _hash_dependency_tree(digest, child / MANIFEST,
                                  stack + (root,))


def artifact_cache_path(root: Path, profile: str, target: str | None,
                        name: str, source: Path, flags: list[str],
                        profile_config: dict | None = None) -> Path:
    digest = hashlib.sha256()
    digest.update((root / MANIFEST).read_bytes())
    lock = root / LOCKFILE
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
        _hash_tree(digest,
                   package_output_dir(dependency, profile, target) / "cache")
    digest.update("\0".join(flags).encode())
    compiler_path = compiler()
    try:
        stat = Path(compiler_path).stat()
        digest.update(f"{stat.st_mtime_ns}:{stat.st_size}".encode())
    except OSError:
        digest.update(compiler_path.encode())
    base = Path(os.environ.get("PLLVM_ARTIFACT_CACHE",
                               Path.home() / ".cache" / "pllvm" / "artifacts"))
    return base / digest.hexdigest()


def load_lock_entries(root: Path) -> dict[str, dict]:
    entries: dict[str, dict] = {}
    for entry in _lock_packages(root):
        if "name" not in entry:
            continue
        name = str(entry["name"])
        if name in entries and entries[name] != entry:
            raise SystemExit(
                f"pllvm: {LOCKFILE} contains conflicting entries for "
                f"package '{name}'")
        entries[name] = entry
    return entries


def ensure_lock(root: Path, document: tomlkit.TOMLDocument,
                offline: bool) -> None:
    lock_path = root / LOCKFILE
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
                    "run 'pllvm update'")

    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}

    def compare(name: str, spec, actual: str) -> None:
        entry = entries.get(actual)
        if entry is None:
            raise SystemExit(
                f"pllvm: dependency '{name}' is missing from {LOCKFILE}; "
                "run 'pllvm update'")
        if isinstance(spec, str):
            if str(entry.get("version", "")) != spec:
                raise SystemExit(
                    f"pllvm: dependency '{name}' no longer matches {LOCKFILE}; "
                    "run 'pllvm update'")
            return
        if not isinstance(spec, dict):
            return
        if "path" in spec and "git" not in spec:
            if str(entry.get("source", "")) != "path" or str(
                    entry.get("path", "")) != str(spec["path"]):
                raise SystemExit(
                    f"pllvm: path dependency '{name}' no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'")
            return
        if "git" in spec:
            if str(entry.get("source", "")) != "git" or str(
                    entry.get("git", "")) != str(spec["git"]):
                raise SystemExit(
                    f"pllvm: git dependency '{name}' no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'")
            for key in ("rev", "tag", "branch"):
                if key in spec and str(entry.get(key, "")) != str(spec[key]):
                    raise SystemExit(
                        f"pllvm: dependency '{name}' {key} no longer matches "
                        f"{LOCKFILE}; run 'pllvm update'")
            if not entry.get("commit"):
                raise SystemExit(
                    f"pllvm: dependency '{name}' has no pinned commit in "
                    f"{LOCKFILE}; run 'pllvm update'")
            if str(entry.get("path", "")) != str(spec.get("path", "")):
                raise SystemExit(
                    f"pllvm: dependency '{name}' path no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'")

    def visit(owner_root: Path, owner_document: tomlkit.TOMLDocument,
              stack: tuple[Path, ...]) -> None:
        dependencies = owner_document.get("dependencies", {})
        if not isinstance(dependencies, dict):
            return
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if isinstance(effective, str):
                compare(str(name), effective, actual)
                continue
            if not isinstance(effective, dict):
                continue
            compare(str(name), effective, actual)
            entry = entries.get(actual)
            if entry is None:
                continue
            dependency_root = None
            if "path" in effective and "git" not in effective:
                dependency_root = (owner_root / str(effective["path"])).resolve()
            elif "git" in effective:
                candidate = owner_root / "vendor" / str(name)
                if effective.get("path"):
                    candidate = candidate / str(effective["path"])
                if candidate.exists():
                    dependency_root = candidate.resolve()
            if dependency_root is None or not (
                    dependency_root / MANIFEST).exists():
                continue
            if dependency_root in stack:
                raise SystemExit(
                    f"pllvm: dependency cycle at '{dependency_root}'")
            visit(dependency_root,
                  load_manifest(dependency_root / MANIFEST),
                  stack + (dependency_root,))

    visit(root, document, (root,))



def write_lockfile(root: Path, document: tomlkit.TOMLDocument,
                   offline: bool, refresh: bool = False,
                   update_name: str | None = None,
                   patches: dict | None = None) -> None:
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
            refresh_this = refresh and (
                update_name is None or name == update_name)
            commit = None if refresh_this else old_commits.get(name)
            if commit is None:
                if offline:
                    raise SystemExit(
                        f"pllvm: no pinned commit for '{name}' in "
                        f"{LOCKFILE} and --offline is set"
                    )
                commit = git_revision(
                    str(spec["git"]), spec.get("rev") or spec.get("tag")
                    or spec.get("branch")
                )
            entry["commit"] = commit
            package_root = owner_root / "vendor" / name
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
                "sources or revisions; align the revisions or use [patch]")
        signatures[actual] = current

    def add_transitive(package_root: Path, dep_document, stack: tuple[Path, ...]):
        nested, names = manifest_dependencies(package_root)
        for name, spec in nested.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            if isinstance(effective, str):
                continue
            check_signature(actual, effective, package_root)
            if actual in seen:
                candidate = package_root
                if isinstance(effective, dict) and "git" in effective:
                    candidate = candidate / "vendor" / actual
                if isinstance(effective, dict) and effective.get("path"):
                    candidate = candidate / str(effective["path"])
                candidate = candidate.resolve()
                if seen[actual] != candidate:
                    raise SystemExit(
                        f"pllvm: package '{actual}' resolves to both "
                        f"'{seen[actual]}' and '{candidate}'")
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
                    add_transitive(child_root, load_manifest(child_manifest),
                                   stack + (child_root,))

    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec, patches)
            check_signature(actual, effective, root)
            entry, package_root = source_entry(actual, effective, root)
            nested, names = manifest_dependencies(package_root)
            entry["dependencies"] = names
            packages.append(_to_toml(entry))
            if package_root is not None:
                seen[actual] = package_root
                manifest_path = package_root / MANIFEST
                if manifest_path.exists():
                    add_transitive(package_root, load_manifest(manifest_path),
                                   (root, package_root))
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
        result = subprocess.run(
            ["git", "ls-remote", url, candidate],
            capture_output=True,
            text=True,
            check=False,
        )
        if result.returncode == 0 and result.stdout.strip():
            return result.stdout.splitlines()[0].split()[0]
    raise SystemExit(f"pllvm: cannot resolve git revision '{ref}' of {url}")


def git_cache_path(url: str) -> Path:
    digest = hashlib.sha256(url.encode("utf-8")).hexdigest()
    base = Path(os.environ.get("PLLVM_GIT_CACHE",
                               Path.home() / ".cache" / "pllvm" / "git"))
    return base / digest


def ensure_git_dependency(name: str, spec: dict, root: Path,
                          offline: bool) -> Path:
    target = root / "vendor" / name
    subdir = spec.get("path")
    package_root = target / str(subdir) if subdir else target
    commits = load_lock_commits(root)
    reference = (
        commits.get(name)
        or spec.get("rev")
        or spec.get("tag")
        or spec.get("branch")
    )
    if (target / ".git").is_dir():
        if reference:
            checkout = subprocess.run(
                ["git", "-C", str(target), "checkout", str(reference)],
                capture_output=True)
            if checkout.returncode != 0:
                if not offline:
                    subprocess.run(
                        ["git", "-C", str(target), "fetch", str(spec["git"])],
                        check=True, capture_output=True)
                subprocess.run(
                    ["git", "-C", str(target), "checkout", str(reference)],
                    check=True, capture_output=True)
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
        subprocess.run(["git", "clone", url, str(cache)], check=True)
    elif not offline:
        subprocess.run(["git", "-C", str(cache), "fetch", "--all"],
                       check=True, capture_output=True)
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        shutil.rmtree(target)
    subprocess.run(["git", "clone", str(cache), str(target)], check=True,
                   capture_output=True)
    if reference:
        subprocess.run(
            ["git", "-C", str(target), "checkout", str(reference)], check=True,
            capture_output=True
        )
    return package_root



def fetch_dependency_graph(owner_root: Path,
                          document: tomlkit.TOMLDocument, patches: dict,
                          offline: bool,
                          stack: tuple[Path, ...] | None = None) -> None:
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
                str(name), effective, owner_root, offline)
        elif "path" in effective:
            dependency_root = (owner_root / str(effective["path"])).resolve()
        else:
            continue
        manifest_path = dependency_root / MANIFEST
        if not manifest_path.exists():
            continue
        if dependency_root in stack:
            raise SystemExit(
                f"pllvm: dependency cycle at '{dependency_root}'")
        fetch_dependency_graph(
            dependency_root, load_manifest(manifest_path), patches, offline,
            stack + (dependency_root,))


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
            raise SystemExit("pllvm: [package].dialect must be an integer")
    targets: set[str] = set()
    lib = document.get("lib")
    entries = []
    if lib is not None:
        if not isinstance(lib, dict):
            raise SystemExit("pllvm: [lib] must be a table")
        entries.append(lib)
    bins = document.get("bin", [])
    if isinstance(bins, dict):
        bins = [bins]
    if not isinstance(bins, list):
        raise SystemExit("pllvm: [[bin]] must be an array of tables")
    entries.extend(bins)
    for entry in entries:
        if not isinstance(entry, dict):
            raise SystemExit("pllvm: target entries must be tables")
        target = str(entry.get("name", name))
        if target in targets:
            raise SystemExit(f"pllvm: duplicate target name '{target}'")
        targets.add(target)
        if "path" not in entry:
            raise SystemExit(f"pllvm: target '{target}' has no path")
    source_dir = root / "src"
    if source_dir.is_dir():
        stems: dict[str, Path] = {}
        for source in sorted(source_dir.rglob("*.pll")):
            existing = stems.get(source.stem)
            if existing is not None:
                raise SystemExit(
                    f"pllvm: duplicate module stem '{source.stem}' in "
                    f"'{existing}' and '{source}'")
            stems[source.stem] = source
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
                raise SystemExit(
                    f"pllvm: dependency '{dep}' has an empty path")
            if any(key in spec for key in ("rev", "tag", "branch")):
                raise SystemExit(
                    f"pllvm: path dependency '{dep}' cannot pin a git revision")
        if "git" in spec:
            references = [key for key in ("rev", "tag", "branch")
                          if key in spec]
            if len(references) > 1:
                raise SystemExit(
                    f"pllvm: dependency '{dep}' specifies multiple references")
            if not str(spec.get("git", "")).strip():
                raise SystemExit(
                    f"pllvm: dependency '{dep}' has an empty git URL")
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
    profile = document.get("profile", {})
    if profile and not isinstance(profile, dict):
        raise SystemExit("pllvm: [profile] must be a table")
    if isinstance(profile, dict):
        for profile_name, table in profile.items():
            if not isinstance(table, dict):
                raise SystemExit(
                    f"pllvm: profile '{profile_name}' must be a table")
            debug = table.get("debug")
            if debug is not None and not isinstance(debug, (bool, str)):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug must be a "
                    "boolean or string")
            if isinstance(debug, str) and debug not in (
                    "full", "line-tables", "line-tables-only"):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug value '{debug}' "
                    "is not supported")
            split = table.get("split-debuginfo")
            if split is not None and str(split) not in ("off", "packed",
                                                        "unpacked"):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].split-debuginfo must be "
                    "off, packed, or unpacked")
            info_format = table.get("debug-info-format")
            if info_format is not None and str(info_format) not in (
                    "dwarf", "codeview"):
                raise SystemExit(
                    f"pllvm: [profile.{profile_name}].debug-info-format must "
                    "be dwarf or codeview")


def _dependency_root(owner_root: Path, name: str, spec: dict,
                     offline: bool) -> Path:
    if "git" in spec:
        return ensure_git_dependency(name, spec, owner_root, offline)
    if "path" in spec:
        requested = (owner_root / str(spec["path"])).resolve()
        vendored = (owner_root / "vendor" / name).resolve()
        if not requested.exists() and vendored.exists():
            return vendored
        return requested
    raise SystemExit(
        f"pllvm: dependency '{name}' is not a path or git source"
    )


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
    lock_path = root / LOCKFILE
    if not lock_path.exists():
        return []
    document = tomlkit.parse(lock_path.read_text())
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    if not isinstance(packages, list):
        return []
    return [dict(entry) for entry in packages if isinstance(entry, dict)]


def prepare_dependency_api(package_root: Path, profile: str,
                           target: str | None) -> Path | None:
    manifest_path = package_root / MANIFEST
    if not manifest_path.exists():
        return None
    document = load_manifest(manifest_path)
    api_dir = package_output_dir(package_root, profile, target) / "api"
    lib = document.get("lib")
    if not isinstance(lib, dict):
        shutil.rmtree(api_dir, ignore_errors=True)
        return None
    name = str(lib.get("name", document.get("package", {}).get(
        "name", package_root.name)))
    interface = package_output_dir(package_root, profile, target) / "cache" / f"{name}.plli"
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
        for module_interface in sorted(prebuilt.glob("*.plli")):
            shutil.copy2(module_interface, source_dir / module_interface.name)
    return api_dir


def dependency_library_objects(root: Path, profile: str,
                               target: str | None, patches: dict,
                               stack: tuple[Path, ...] | None = None) -> list[str]:
    stack = stack or ()
    if root in stack:
        return []
    stack = stack + (root,)
    manifest_path = root / MANIFEST
    if not manifest_path.exists():
        return []
    document = load_manifest(manifest_path)
    objects: list[str] = []
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        return objects
    for name, spec in dependencies.items():
        effective, _ = _effective_dependency(str(name), spec, patches)
        if not isinstance(effective, dict):
            continue
        if "path" in effective and "git" not in effective:
            dependency_root = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            dependency_root = root / "vendor" / str(name)
            if effective.get("path"):
                dependency_root = dependency_root / str(effective["path"])
        else:
            continue
        if not dependency_root.exists():
            continue
        objects.extend(
            dependency_library_objects(dependency_root, profile, target,
                                       patches, stack))
        dependency_document = load_manifest(dependency_root / MANIFEST)
        lib = dependency_document.get("lib")
        if isinstance(lib, dict):
            lib_name = str(lib.get("name", dependency_document.get(
                "package", {}).get("name", dependency_root.name)))
            output = package_output_dir(dependency_root, profile, target) / lib_name
            if output.exists():
                objects.append(str(output))
            lib_stem = Path(str(lib.get("path", "lib.pll"))).stem
            prebuilt = (package_output_dir(dependency_root, profile, target) /
                        "cache" / "prebuilt")
            if prebuilt.is_dir():
                for module_object in sorted(prebuilt.glob("*.o")):
                    if module_object.stem == lib_stem:
                        continue
                    objects.append(str(module_object))
    return objects


def dependency_flags(document: tomlkit.TOMLDocument, root: Path,
                     profile: str, target: str | None = None,
                     offline: bool = False,
                     patches: dict | None = None) -> list[str]:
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
            flags.extend(["-I", str(source)])
        include = package_output_dir(package_root, profile, target) / "include"
        if include.is_dir():
            flags.extend(["-I", str(include)])

    def visit(owner_root: Path, owner_document: tomlkit.TOMLDocument,
              patches: dict, stack: tuple[Path, ...]) -> None:
        dependencies = owner_document.get("dependencies", {})
        if not isinstance(dependencies, dict):
            return
        for name, spec in dependencies.items():
            effective, actual = _effective_dependency(str(name), spec,
                                                      patches)
            if isinstance(effective, str):
                continue
            if not isinstance(effective, dict):
                raise SystemExit(
                    f"pllvm: dependency '{name}' must be a string or table")
            package_root = _dependency_root(owner_root, str(name), effective,
                                            offline)
            if package_root in stack:
                raise SystemExit(f"pllvm: dependency cycle at '{package_root}'")
            manifest_path = package_root / MANIFEST
            if not manifest_path.exists():
                raise SystemExit(
                    f"pllvm: dependency '{name}' has no {MANIFEST} in "
                    f"'{package_root}'"
                )
            dependency_document = load_manifest(manifest_path)
            dependency_name = str(
                dependency_document.get("package", {}).get(
                    "name", package_root.name))
            if dependency_name != actual:
                raise SystemExit(
                    f"pllvm: dependency '{name}' names package "
                    f"'{dependency_name}' but the manifest expects '{actual}'"
                )
            add_package(package_root, actual)
            visit(package_root, dependency_document, patches,
                  stack + (package_root,))

    visit(root, document, root_patches, (root,))
    return flags


def resolve_profile(document: tomlkit.TOMLDocument, name: str) -> dict:
    table = document.get("profile", {})
    if not isinstance(table, dict):
        table = {}
    builtins = {
        "dev": {"opt-level": 0, "debug": False},
        "release": {"opt-level": 2, "debug": False},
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
            if key != "inherits":
                result[key] = value
        active.remove(profile)
        return result

    return resolve(name)


class BuildContext:
    def __init__(self, root: Path, package: str, profile: str,
                 target: str | None, out_dir: Path, cfgs: list[str],
                 env: dict[str, str], flags: list[str]):
        self.api_version = 1
        self.package = package
        self.profile = profile
        self.target = target or ""
        self.out_dir = out_dir
        self.cfgs = cfgs
        self.env = env
        self.extra_objects: list[str] = []
        self.extra_libs: list[str] = []
        self.default_called = False
        self._root = root
        self._flags = flags
        self.targets: list[dict] = []
        self.built: dict[str, str] = {}
        self.headers: dict[str, str] = {}
        self.interfaces: dict[str, str] = {}

    def run(self, command: list[str], cwd: str | None = None,
            env: dict[str, str] | None = None, check: bool = True) -> int:
        merged_env = self.env
        if env:
            merged_env = dict(self.env)
            merged_env.update(env)
        directory = self._root if cwd is None else self._root / cwd
        result = subprocess.run([str(item) for item in command],
                                cwd=directory, env=merged_env)
        if check and result.returncode != 0:
            raise SystemExit(result.returncode)
        return result.returncode

    def compile(self, source: str, module: str | None = None,
                out: str | None = None,
                flags: list[str] | None = None) -> Path:
        source_path = self._root / source
        stem = source_path.stem
        module_name = module or stem
        if "." not in module_name:
            module_name = f"{self.package}.{module_name}"
        destination = Path(out) if out else self.out_dir / f"{stem}.o"
        if not destination.is_absolute():
            destination = self._root / destination
        destination.parent.mkdir(parents=True, exist_ok=True)
        command = [compiler(), str(source_path), "--module-path", module_name,
                   "--emit-obj", "-o", str(destination), *self._flags]
        if flags:
            command.extend(flags)
        for cfg in self.cfgs:
            command.extend(["--cfg", cfg])
        self.run(command)
        self.extra_objects.append(str(destination))
        return destination

    def link(self, name: str, objects: list[str] | None = None,
             libs: list[str] | None = None,
             flags: list[str] | None = None) -> Path:
        destination = self.out_dir / name
        inputs = list(objects or [])
        for item in inputs:
            path = Path(item)
            if not path.is_absolute():
                inputs[inputs.index(item)] = str(self._root / path)
        command = ["clang", *inputs, "-o", str(destination)]
        for library in (libs or []):
            command.append(f"-l{library}")
        if flags:
            command.extend(flags)
        self.run(command)
        return destination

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
            raise SystemExit(
                f"pllvm: Python interpreter '{selected}' was not found")
        candidate = found
    try:
        probe = subprocess.run(
            [candidate, "-c",
             "import sys; raise SystemExit(0 if sys.version_info >= (3, 11) "
             "else 1)"],
            capture_output=True)
    except OSError:
        raise SystemExit(
            f"pllvm: Python interpreter '{candidate}' was not found")
    if probe.returncode != 0:
        raise SystemExit(
            f"pllvm: '{candidate}' is not Python 3.11 or newer")
    return candidate


def run_build_script(script: Path, context: BuildContext,
                     python: str | None = None) -> None:
    interpreter = resolve_build_python(python)
    driver = Path(__file__).with_name("build_driver.py")
    with tempfile.TemporaryDirectory(prefix="pllvm-build-") as directory:
        context_path = Path(directory) / "context.json"
        result_path = Path(directory) / "result.json"
        context_path.write_text(json.dumps({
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
        }))
        result = subprocess.run(
            [interpreter, str(driver), str(script), str(context_path),
             str(result_path)],
            cwd=context._root, env=context.env)
        if result.returncode != 0:
            raise SystemExit(result.returncode)
        data = json.loads(result_path.read_text())
    context.cfgs[:] = [str(item) for item in data["cfgs"]]
    context.extra_objects.extend(str(item) for item in data["extra_objects"])
    context.extra_libs.extend(str(item) for item in data["extra_libs"])
    context.default_called = bool(data["default_called"])
    context.built = {str(key): str(value)
                     for key, value in data.get("built", {}).items()}
    context.headers = {str(key): str(value)
                       for key, value in data.get("headers", {}).items()}
    context.interfaces = {str(key): str(value)
                          for key, value in data.get("interfaces", {}).items()}


class BuildState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.built: set[Path] = set()
        self.building: dict[Path, threading.Event] = {}
        self.failed: dict[Path, BaseException] = {}
        self.packages: dict[str, Path] = {}


def precompile_package_modules(root: Path, document: tomlkit.TOMLDocument,
                               package_name: str, flags: list[str],
                               cache_dir: Path, jobs: int) -> int:
    sources = sorted((root / "src").rglob("*.pll"))
    if len(sources) < 2:
        return 0
    lib = document.get("lib")
    library_path = None
    if isinstance(lib, dict):
        library_path = (root / str(lib["path"])).resolve()
    modules: dict[Path, str] = {}
    for source in sources:
        resolved = source.resolve()
        if library_path is not None and resolved == library_path:
            modules[resolved] = package_name
        else:
            modules[resolved] = f"{package_name}.{source.stem}"
    dependencies: dict[Path, set[Path]] = {path: set() for path in modules}
    import_pattern = re.compile(r"^\s*import\s+([A-Za-z_][A-Za-z0-9_.]*)",
                                re.MULTILINE)
    by_stem = {path.stem: path for path in modules}
    for path in modules:
        try:
            text = path.read_text()
        except OSError:
            continue
        for name in import_pattern.findall(text):
            if name.startswith("pllvm."):
                continue
            if name.startswith(package_name + "."):
                name = name[len(package_name) + 1:]
            stem = name.split(".")[-1]
            target = by_stem.get(stem)
            if target is not None and target != path:
                dependencies[path].add(target)
    built: set[Path] = set()
    remaining = dict(dependencies)
    prebuilt = cache_dir / "prebuilt"
    prebuilt.mkdir(parents=True, exist_ok=True)
    while remaining:
        ready = [path for path, deps in remaining.items()
                 if deps.issubset(built)]
        if not ready:
            raise SystemExit(
                "pllvm: dependency cycle among package modules: " +
                ", ".join(sorted(path.name for path in remaining)))
        commands = []
        for path in ready:
            module = modules[path]
            object_path = prebuilt / f"{path.stem}.o"
            interface_path = prebuilt / f"{path.stem}.plli"
            commands.append([
                compiler(), str(path), "--module-path", module,
                "--emit-obj", "-o", str(object_path), "--emit-interface",
                str(interface_path), "--cache-dir", str(cache_dir), *flags,
            ])
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=max(1, min(int(jobs), len(commands)))) as executor:
            results = list(executor.map(
                lambda command: subprocess.run(command, capture_output=True,
                                               text=True), commands))
        for path, result in zip(ready, results):
            if result.returncode != 0:
                if result.stdout:
                    sys.stderr.write(result.stdout)
                if result.stderr:
                    sys.stderr.write(result.stderr)
                return result.returncode
            built.add(path)
            del remaining[path]
    return 0


def command_build(args: argparse.Namespace) -> int:
    root_override = getattr(args, "root", None)
    start = Path(root_override) if root_override else Path.cwd()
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


def _build_package(args: argparse.Namespace, state: BuildState,
                   root: Path) -> int:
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
    profile_config = resolve_profile(document, profile)
    inherited_patches = getattr(args, "patches", None)
    patches = dict(inherited_patches) if isinstance(inherited_patches, dict) else {}
    own_patches = document.get("patch", {})
    if isinstance(own_patches, dict):
        patches.update(own_patches)
    offline = bool(getattr(args, "offline", False))
    fetch_dependency_graph(root, document, patches, offline)
    ensure_lock(root, document, offline)
    output_dir = package_output_dir(root, profile, args.target)
    output_dir.mkdir(parents=True, exist_ok=True)
    dependencies = document.get("dependencies", {})
    dependency_roots: list[Path] = []
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            effective, _ = _effective_dependency(str(name), spec, patches)
            if not isinstance(effective, dict):
                continue
            if "git" in effective:
                dependency_root = ensure_git_dependency(
                    str(name), effective, root,
                    bool(getattr(args, "offline", False)))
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
            if dependency_root not in dependency_roots:
                dependency_roots.append(dependency_root)
    stack = tuple(getattr(args, "build_stack", ()))
    jobs = getattr(args, "jobs", None) or min(32, os.cpu_count() or 1)
    if dependency_roots:
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=max(1, int(jobs))) as executor:
            futures = []
            for dependency_root in dependency_roots:
                nested = argparse.Namespace(
                    release=args.release,
                    profile=getattr(args, "profile", None),
                    target=getattr(args, "target", None),
                    offline=getattr(args, "offline", False),
                    jobs=getattr(args, "jobs", None),
                    python=getattr(args, "python", None),
                    root=dependency_root,
                    build_stack=stack + (root,),
                    build_state=state,
                    patches=patches,
                )
                futures.append(executor.submit(command_build, nested))
            for future in futures:
                if future.result() != 0:
                    return 1
    for dependency_root in dependency_roots:
        prepare_dependency_api(dependency_root, profile, args.target)
    flags = dependency_flags(document, root, profile, args.target,
                             bool(getattr(args, "offline", False)), patches)
    for object_path in dependency_library_objects(
            root, profile, args.target, patches):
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
    flags.extend(["--cfg", f"profile={profile}"])
    profile_cfgs = profile_config.get("cfg", {})
    if isinstance(profile_cfgs, dict):
        for key, value in profile_cfgs.items():
            if isinstance(value, bool):
                value = "true" if value else "false"
            flags.extend(["--cfg", f"{key}={value}"])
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
                f"pllvm: profile '{profile}' has invalid split-debuginfo "
                f"'{split_kind}'")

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
                f"\"generate\" with pgo-kind = \"sample\"")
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
    targets: list[tuple[str, Path, bool]] = []
    lib = document.get("lib")
    if isinstance(lib, dict):
        targets.append((str(lib.get("name", package_name)),
                        root / str(lib["path"]), True))
    bins = document.get("bin", [])
    if isinstance(bins, dict):
        bins = [bins]
    for entry in bins:
        if isinstance(entry, dict):
            targets.append((str(entry.get("name", package_name)),
                            root / str(entry["path"]), False))
    include_dir = output_dir / "include"
    include_dir.mkdir(parents=True, exist_ok=True)
    for _, source, _ in targets:
        if not source.exists():
            raise SystemExit(f"pllvm: source file '{source}' not found")
    build_config = document.get("build", {})
    script_name = "build.py"
    if isinstance(build_config, dict) and build_config.get("script"):
        script_name = str(build_config["script"])
    build_script = root / script_name
    configured_script = isinstance(build_config, dict) and bool(
        build_config.get("script"))
    if configured_script and not build_script.exists():
        raise SystemExit(
            f"pllvm: configured build script '{build_script}' not found")
    if build_script.exists():
        print(f"running build script {build_script}")
        environment = dict(os.environ)
        environment["PLLVM_OUT_DIR"] = str(output_dir)
        environment["PLLVM_PROFILE"] = profile
        environment["PLLVM_TARGET"] = args.target or ""
        context_cfgs = [f"profile={profile}"]
        if isinstance(profile_cfgs, dict):
            context_cfgs.extend(
                f"{key}={'true' if value else 'false'}"
                if isinstance(value, bool) else f"{key}={value}"
                for key, value in profile_cfgs.items())
        context = BuildContext(root, package_name, profile, args.target,
                               output_dir, context_cfgs, environment, flags)
        context.targets = [
            {
                "name": name,
                "source": str(source.relative_to(root)),
                "module": (
                    package_name if is_library
                    else (package_name if name == package_name else name)),
                "library": is_library,
            }
            for name, source, is_library in targets
        ]
        run_build_script(build_script, context,
                         getattr(args, "python", None))
        for cfg in context.cfgs:
            if cfg not in context_cfgs:
                flags.extend(["--cfg", cfg])
        for library in context.extra_libs:
            flags.extend(["-l", str(library)])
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
            (output_dir / "build.json").write_text(
                json.dumps(metadata, indent=2))
            return 0
        if not context.default_called:
            build_custom = {
                "targets": {str(Path(path).stem): str(path)
                            for path in context.extra_objects},
            }
            (output_dir / "build.json").write_text(
                json.dumps(build_custom, indent=2))
            return 0
    if not targets:
        raise SystemExit("pllvm: manifest has no [[bin]] or [lib]")
    build_config = document.get("build", {})
    if isinstance(build_config, dict):
        libraries = build_config.get("libs", [])
        if isinstance(libraries, str):
            libraries = [libraries]
        for library in libraries:
            flags.extend(["-l", str(library)])
    precompile_status = precompile_package_modules(
        root, document, package_name, flags, output_dir / "cache", jobs)
    if precompile_status != 0:
        return precompile_status
    prebuilt = output_dir / "cache" / "prebuilt"
    target_stems = {source.stem for _, source, _ in targets}
    for object_path in sorted(prebuilt.glob("*.o")):
        if object_path.stem not in target_stems:
            flags.extend(["--link-object", str(object_path)])
    custom_headers = False
    for _, source, _ in targets:
        try:
            if "#[c_header" in source.read_text():
                custom_headers = True
        except OSError:
            pass

    def build_target(target: tuple[str, Path, bool]):
        name, source, is_library = target
        before = {path: path.stat().st_mtime_ns
                  for path in include_dir.glob("*.h")}
        output = output_dir / name
        cache_dir = output_dir / "cache"
        module_path = package_name if is_library else name
        artifact = artifact_cache_path(root, profile, args.target, name,
                                       source, flags, profile_config)
        if artifact.is_dir():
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
            compiler(), str(source), "--module-path", module_path,
            "-o", str(output), "--emit-header-dir", str(include_dir),
            "--cache-dir", str(cache_dir), *flags,
        ]
        if is_library:
            command.insert(2, "--emit-obj")
            interface = output_dir / "cache" / f"{name}.plli"
            interface.parent.mkdir(parents=True, exist_ok=True)
            command.extend(["--emit-interface", str(interface)])
        print(" ".join(command), flush=True)
        result = subprocess.run(command)
        if result.returncode != 0:
            return result.returncode, None, None
        expected = include_dir / f"{name}.h"
        header = expected
        if not expected.exists():
            generated = [
                path for path in include_dir.glob("*.h")
                if before.get(path) != path.stat().st_mtime_ns
            ]
            if len(generated) != 1:
                return 1, None, None
            header = generated[0]
        if not output.exists():
            return 1, None, None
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

    results = []
    if len(targets) > 1 and not custom_headers:
        with concurrent.futures.ThreadPoolExecutor(
                max_workers=min(len(targets), int(jobs))) as executor:
            results = list(executor.map(build_target, targets))
    else:
        results = [build_target(target) for target in targets]
    built: dict[str, Path] = {}
    headers: dict[str, Path] = {}
    interfaces: dict[str, Path] = {}
    for (name, _, is_library), (status, output, header) in zip(targets, results):
        if status != 0:
            return status
        built[name] = output
        headers[name] = header
        if is_library:
            interfaces[name] = output_dir / "cache" / f"{name}.plli"
    if built:
        metadata = {
            "targets": {name: str(path) for name, path in built.items()},
            "headers": {name: str(path) for name, path in headers.items()},
            "interfaces": {
                name: str(path) for name, path in interfaces.items()
            },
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
        (output_dir / "build.json").write_text(
            json.dumps(metadata, indent=2)
        )
    return 0


def command_run(args: argparse.Namespace) -> int:
    build_args = argparse.Namespace(
        release=args.release, profile=args.profile, target=None,
        offline=args.offline, python=getattr(args, "python", None)
    )
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    if command_build(build_args) != 0:
        return 1
    package_name = str(document.get("package", {}).get("name", root.name))
    bins = document.get("bin", [])
    if isinstance(bins, dict):
        bins = [bins]
    name = args.bin or (str(bins[0].get("name", package_name)) if bins else package_name)
    profile = args.profile or ("release" if args.release else "dev")
    binary = package_output_dir(root, profile, None) / name
    if not binary.exists():
        raise SystemExit(f"pllvm: binary '{binary}' was not built")
    run_args = list(args.args)
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    environment = os.environ.copy()
    pgo_output = None
    build_json = package_output_dir(root, profile, None) / "build.json"
    if build_json.exists():
        try:
            metadata = json.loads(build_json.read_text())
        except (OSError, ValueError):
            metadata = {}
        if isinstance(metadata, dict):
            pgo_output = metadata.get("pgo-output")
    if not pgo_output:
        resolved = resolve_profile(document, profile)
        pgo_output = resolved.get("pgo-output")
    if pgo_output:
        output = Path(str(pgo_output))
        if not output.is_absolute():
            output = root / output
        output.mkdir(parents=True, exist_ok=True)
        environment.setdefault(
            "LLVM_PROFILE_FILE", str(output / "default-%p.profraw")
        )
    return subprocess.run([str(binary), *run_args],
                          env=environment).returncode


def command_add(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    dependencies = document.setdefault("dependencies", tomlkit.table())
    references = [key for key in ("rev", "tag", "branch")
                  if getattr(args, key, None)]
    if len(references) > 1:
        raise SystemExit(
            "pllvm: --rev, --tag, and --branch are mutually exclusive")
    if args.path and args.git:
        table = tomlkit.inline_table()
        table["git"] = args.git
        table["path"] = args.path
        for key in references:
            table[key] = getattr(args, key)
        dependencies[args.name] = table
    elif args.path:
        if references:
            raise SystemExit(
                "pllvm: a path dependency cannot specify a git reference")
        dependencies[args.name] = {"path": args.path}
    elif args.git:
        table = tomlkit.inline_table()
        table["git"] = args.git
        for key in references:
            table[key] = getattr(args, key)
        dependencies[args.name] = table
    else:
        if references:
            raise SystemExit(
                "pllvm: --rev, --tag, and --branch require --git")
        dependencies[args.name] = args.version or "*"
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
    document = load_manifest(manifest_path)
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
                dependency_root = package_root / "vendor" / dependency
                if spec.get("path"):
                    dependency_root = dependency_root / str(spec["path"])
            else:
                print(f"{'  ' * (depth + 1)}{dependency} {spec}")
                continue
            dependency_manifest = dependency_root / MANIFEST
            if dependency_manifest.exists():
                visit(dependency_root,
                      load_manifest(dependency_manifest), depth + 1)
            else:
                print(f"{'  ' * (depth + 1)}{dependency} {dependency_root}")

    visit(root, document, 0)
    return 0


def command_clean(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    build = manifest_path.parent / "build"
    if build.exists():
        shutil.rmtree(build)
    print("removed build directory")
    return 0


def command_vendor(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    vendor = root / "vendor"
    vendor.mkdir(exist_ok=True)
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if isinstance(spec, dict) and "path" in spec:
                source = (root / str(spec["path"])).resolve()
                target = vendor / name
                if target.exists():
                    shutil.rmtree(target)
                shutil.copytree(source, target)
                print(f"vendored {name} from {source}")
            elif isinstance(spec, dict) and "git" in spec:
                ensure_git_dependency(
                    str(name), spec, root,
                    bool(getattr(args, "offline", False)))
                print(f"vendored {name} from {spec['git']}")
    return command_lock(args)


def command_lock(args: argparse.Namespace, refresh: bool = False) -> int:
    update_name = getattr(args, "update_name", None)
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    write_lockfile(root, document, bool(getattr(args, "offline", False)),
                   refresh, update_name)
    print(f"wrote {LOCKFILE}")
    return 0

def command_fetch(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    entries = load_lock_entries(root)
    if entries:
        for name, entry in entries.items():
            if entry.get("source") != "git":
                continue
            spec = {key: entry[key] for key in
                    ("git", "path", "rev", "tag", "branch") if key in entry}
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


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="pllvm")
    subcommands = parser.add_subparsers(dest="command", required=True)
    new = subcommands.add_parser("new", help="create a package")
    new.add_argument("path")
    new.add_argument("--name")
    new.add_argument("--lib", action="store_true")
    new.add_argument("--bin", action="store_true")
    new.set_defaults(func=command_new)
    build = subcommands.add_parser("build", help="build the current package")
    build.add_argument("--release", action="store_true")
    build.add_argument("--profile")
    build.add_argument("-j", "--jobs", type=int)
    build.add_argument("--target")
    build.add_argument("--python")
    build.add_argument("--offline", action="store_true")
    build.set_defaults(func=command_build)
    run = subcommands.add_parser("run", help="build and run the package")
    run.add_argument("--release", action="store_true")
    run.add_argument("--profile")
    run.add_argument("--bin")
    run.add_argument("--python")
    run.add_argument("--offline", action="store_true")
    run.add_argument("args", nargs=argparse.REMAINDER)
    run.set_defaults(func=command_run)
    add = subcommands.add_parser("add", help="add a dependency")
    add.add_argument("name")
    add.add_argument("version", nargs="?")
    add.add_argument("--path")
    add.add_argument("--git")
    add.add_argument("--rev")
    add.add_argument("--tag")
    add.add_argument("--branch")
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
    vendor.set_defaults(func=command_vendor)
    fetch = subcommands.add_parser("fetch", help="fetch dependencies")
    fetch.add_argument("--offline", action="store_true")
    fetch.set_defaults(func=command_fetch)
    update = subcommands.add_parser("update", help="update the lockfile")
    update.add_argument("name", nargs="?")
    update.add_argument("--offline", action="store_true")
    update.set_defaults(func=command_update)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)
