"""Command-line package tool. Manifest edits use tomlkit."""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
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


def artifact_cache_path(root: Path, profile: str, target: str | None,
                        name: str, source: Path, flags: list[str]) -> Path:
    digest = hashlib.sha256()
    digest.update((root / MANIFEST).read_bytes())
    lock = root / LOCKFILE
    if lock.exists():
        digest.update(lock.read_bytes())
    digest.update(source.read_bytes())
    digest.update(profile.encode())
    digest.update((target or "").encode())
    digest.update(name.encode())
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
    lock_path = root / LOCKFILE
    if not lock_path.exists():
        return {}
    document = tomlkit.parse(lock_path.read_text())
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    entries: dict[str, dict] = {}
    if isinstance(packages, list):
        for entry in packages:
            if isinstance(entry, dict) and "name" in entry:
                entries[str(entry["name"])] = dict(entry)
    return entries


def ensure_lock(root: Path, document: tomlkit.TOMLDocument,
                offline: bool) -> None:
    lock_path = root / LOCKFILE
    if not lock_path.exists():
        write_lockfile(root, document, offline)
        return
    entries = load_lock_entries(root)
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        dependencies = {}
    for name, spec in dependencies.items():
        entry = entries.get(str(name))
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
            continue
        if not isinstance(spec, dict):
            continue
        if "path" in spec and "git" not in spec:
            if str(entry.get("path", "")) != str(spec["path"]):
                raise SystemExit(
                    f"pllvm: path dependency '{name}' no longer matches "
                    f"{LOCKFILE}; run 'pllvm update'"
                )
            continue
        if "git" in spec:
            if str(entry.get("git", "")) != str(spec["git"]):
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


def write_lockfile(root: Path, document: tomlkit.TOMLDocument,
                   offline: bool, refresh: bool = False,
                   update_name: str | None = None) -> None:
    dependencies = document.get("dependencies", {})
    old_commits = load_lock_commits(root)
    lock = tomlkit.document()
    packages = tomlkit.array()
    seen: dict[str, Path] = {}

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
            refresh_this = refresh and (
                not update_name or name == update_name)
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
        return nested, [str(name) for name in nested]

    def add_transitive(package_root: Path, dep_document, stack: tuple[Path, ...]):
        nested, names = manifest_dependencies(package_root)
        for name, spec in nested.items():
            actual = str(spec.get("package", name)) if isinstance(spec, dict) else name
            if actual in seen:
                continue
            entry, root_path = source_entry(actual, spec, package_root)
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
            entry, package_root = source_entry(str(name), spec, root)
            nested, names = manifest_dependencies(package_root)
            entry["dependencies"] = names
            packages.append(_to_toml(entry))
            if package_root is not None:
                seen[str(name)] = package_root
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


def dependency_flags(document: tomlkit.TOMLDocument, root: Path,
                     profile: str, target: str | None = None,
                     offline: bool = False) -> list[str]:
    flags: list[str] = []
    root_patches = document.get("patch", {})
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
        flags.extend(["--package", f"{actual}={package_root}"])
        source = package_root / "src"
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
            effective = spec
            if name in patches:
                patch = patches[name]
                if isinstance(patch, dict) and "path" in patch:
                    effective = patch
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
            actual = str(effective.get("package", name))
            if dependency_name != actual:
                raise SystemExit(
                    f"pllvm: dependency '{name}' names package "
                    f"'{dependency_name}' but the manifest expects '{actual}'"
                )
            add_package(package_root, actual)
            visit(package_root, dependency_document, root_patches,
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


class BuildState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.built: set[Path] = set()
        self.building: dict[Path, threading.Event] = {}
        self.failed: dict[Path, BaseException] = {}
        self.packages: dict[str, Path] = {}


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
    ensure_lock(root, document, bool(getattr(args, "offline", False)))
    output_dir = package_output_dir(root, profile, args.target)
    output_dir.mkdir(parents=True, exist_ok=True)
    dependencies = document.get("dependencies", {})
    dependency_roots: list[Path] = []
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if not isinstance(spec, dict):
                continue
            if "git" in spec:
                dependency_root = ensure_git_dependency(
                    str(name), spec, root,
                    bool(getattr(args, "offline", False)))
            elif "path" in spec:
                dependency_root = (root / str(spec["path"])).resolve()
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
                )
                futures.append(executor.submit(command_build, nested))
            for future in futures:
                if future.result() != 0:
                    return 1
    flags = dependency_flags(document, root, profile, args.target,
                             bool(getattr(args, "offline", False)))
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
    if split_debug and str(split_debug) != "off":
        flags.append("--split-dwarf")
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
        run_build_script(build_script, context,
                         getattr(args, "python", None))
        for cfg in context.cfgs:
            if cfg not in context_cfgs:
                flags.extend(["--cfg", cfg])
        for library in context.extra_libs:
            flags.extend(["-l", str(library)])
        for path in context.extra_objects:
            flags.extend(["--link-object", str(path)])
        if not context.default_called:
            build_custom = {
                "targets": {str(Path(path).stem): str(path)
                            for path in context.extra_objects},
            }
            (output_dir / "build.json").write_text(
                json.dumps(build_custom, indent=2))
            return 0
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
    if not targets:
        raise SystemExit("pllvm: manifest has no [[bin]] or [lib]")
    include_dir = output_dir / "include"
    include_dir.mkdir(parents=True, exist_ok=True)
    for name, source, _ in targets:
        if not source.exists():
            raise SystemExit(f"pllvm: source file '{source}' not found")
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
        cache_dir = output_dir / "cache" / name
        module_path = package_name if is_library else name
        artifact = artifact_cache_path(root, profile, args.target, name,
                                       source, flags)
        if artifact.is_dir():
            cached_output = artifact / "output"
            if cached_output.exists():
                shutil.copy2(cached_output, output)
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
        if profile_config.get("pgo-output"):
            metadata["pgo-output"] = str(profile_config["pgo-output"])
        if profile_config.get("pgo-profile"):
            metadata["pgo-profile"] = str(profile_config["pgo-profile"])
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
    profile_table = document.get("profile", {})
    if isinstance(profile_table, dict):
        selected = profile_table.get(profile, {})
        if isinstance(selected, dict) and selected.get("pgo-output"):
            output = Path(str(selected["pgo-output"]))
            if not output.is_absolute():
                output = root / output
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
        dependencies = document.get("dependencies", {})
        if isinstance(dependencies, dict):
            for name, spec in dependencies.items():
                if isinstance(spec, dict) and "git" in spec:
                    ensure_git_dependency(str(name), spec, root, args.offline)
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
