"""Dependency resolution, lockfiles, and git sources."""

from __future__ import annotations

import hashlib
import os
import platform
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

import tomlkit

from .targets import collect_targets
from .workspace import (
    LOCKFILE,
    MANIFEST,
    _hash_tree,
    _remove_path,
    compiler,
    host_target_triple,
    load_lockfile,
    load_manifest,
    lock_root,
    package_is_workspace_member,
    package_output_dir,
    vendor_root,
    workspace_members,
    workspace_root_for_package,
)

DEPENDENCY_KINDS = ("normal", "dev", "build")

DEPENDENCY_TABLES = {
    "normal": "dependencies",
    "dev": "dev-dependencies",
    "build": "build-dependencies",
}

_TARGET_VALUE_KEYS = {
    "target_arch": "arch",
    "target_os": "os",
    "target_family": "family",
    "target_env": "env",
    "target_vendor": "vendor",
    "target_pointer_width": "pointer_width",
}

_UNIX_SYSTEMS = {
    "aix",
    "android",
    "darwin",
    "dragonfly",
    "freebsd",
    "fuchsia",
    "haiku",
    "horizon",
    "illumos",
    "ios",
    "linux",
    "macos",
    "netbsd",
    "nto",
    "openbsd",
    "redox",
    "solaris",
    "tvos",
    "visionos",
    "vxworks",
    "watchos",
}


@dataclass(frozen=True)
class DependencyDeclaration:
    name: str
    spec: object
    kind: str
    target: str | None = None


@dataclass(frozen=True)
class _TargetInfo:
    arch: str
    os: str
    family: str
    env: str
    vendor: str
    pointer_width: str


def _normalize_arch(value: str) -> str:
    arch = value.lower()
    if arch.startswith("x86_64") or arch.startswith("amd64"):
        return "x86_64"
    if arch.startswith(("i386", "i486", "i586", "i686")):
        return "x86"
    if arch.startswith("x86"):
        return "x86"
    if arch.startswith("aarch64") or arch.startswith("arm64"):
        return "aarch64"
    if arch.startswith(("arm", "thumb")):
        return "arm"
    if arch.startswith("riscv64"):
        return "riscv64"
    if arch.startswith("riscv32"):
        return "riscv32"
    if arch.startswith(("powerpc64", "ppc64")):
        return "powerpc64"
    if arch.startswith(("powerpc", "ppc")):
        return "powerpc"
    if arch.startswith("mips64"):
        return "mips64"
    if arch.startswith("mips"):
        return "mips"
    if arch.startswith("s390x"):
        return "s390x"
    if arch.startswith("sparc64"):
        return "sparc64"
    if arch.startswith("sparc"):
        return "sparc"
    if arch.startswith("wasm64"):
        return "wasm64"
    if arch.startswith("wasm32"):
        return "wasm32"
    if arch.startswith("loongarch64"):
        return "loongarch64"
    if arch.startswith("loongarch32"):
        return "loongarch32"
    return arch


_POINTER_WIDTHS = {
    "x86_64": "64",
    "x86": "32",
    "aarch64": "64",
    "arm": "32",
    "riscv64": "64",
    "riscv32": "32",
    "powerpc64": "64",
    "powerpc": "32",
    "mips64": "64",
    "mips": "32",
    "s390x": "64",
    "sparc64": "64",
    "sparc": "32",
    "wasm64": "64",
    "wasm32": "32",
    "loongarch64": "64",
    "loongarch32": "32",
}


def _target_os(value: str) -> str:
    system = value.lower()
    if system in ("darwin", "macos", "macosx"):
        return "macos"
    if system in ("win32", "windows", "winnt"):
        return "windows"
    for name in (
        "linux",
        "freebsd",
        "netbsd",
        "openbsd",
        "dragonfly",
        "solaris",
        "illumos",
        "android",
        "ios",
        "tvos",
        "watchos",
        "visionos",
        "wasi",
        "emscripten",
        "fuchsia",
        "haiku",
        "redox",
        "none",
        "unknown",
    ):
        if system.startswith(name):
            return name
    return system or "unknown"


def _target_env(value: str) -> str:
    environment = value.lower()
    for name in (
        "gnu",
        "musl",
        "msvc",
        "uclibc",
        "newlib",
        "sgx",
        "ohos",
        "android",
        "sim",
        "macabi",
        "llvm",
    ):
        if environment.startswith(name):
            return name
    if environment in ("", "unknown", "none"):
        return ""
    return environment


def _target_family(arch: str, system: str) -> str:
    if system == "windows":
        return "windows"
    if system in _UNIX_SYSTEMS:
        return "unix"
    if arch.startswith("wasm") or system in ("wasi", "emscripten"):
        return "wasm"
    return ""


def _target_info_from_triple(triple: str) -> _TargetInfo:
    parts = [part for part in triple.split("-") if part]
    arch = _normalize_arch(parts[0]) if parts else "unknown"
    if len(parts) >= 3:
        vendor = parts[1]
        system = _target_os(parts[2])
        env = _target_env("-".join(parts[3:])) if len(parts) > 3 else ""
    elif len(parts) == 2:
        vendor = "unknown"
        system = _target_os(parts[1])
        env = ""
    else:
        vendor = "unknown"
        system = "unknown"
        env = ""
    return _TargetInfo(
        arch=arch,
        os=system,
        family=_target_family(arch, system),
        env=env,
        vendor=vendor,
        pointer_width=_POINTER_WIDTHS.get(arch, ""),
    )


def _host_target_info() -> _TargetInfo:
    arch = _normalize_arch(platform.machine() or "unknown")
    if os.name == "nt":
        system, vendor, environment = "windows", "pc", "msvc"
    elif sys.platform == "darwin":
        system, vendor, environment = "macos", "apple", ""
    else:
        system = "linux" if sys.platform.startswith("linux") else sys.platform
        vendor, environment = "unknown", "gnu" if system == "linux" else ""
    return _TargetInfo(
        arch=arch,
        os=system,
        family=_target_family(arch, system),
        env=environment,
        vendor=vendor,
        pointer_width=str(struct.calcsize("P") * 8),
    )


def _active_target_info(target: str | None) -> _TargetInfo:
    triple = target or host_target_triple()
    if triple:
        return _target_info_from_triple(triple)
    return _host_target_info()


def _fallback_host_triple() -> str:
    info = _host_target_info()
    triple = f"{info.arch}-{info.vendor}-{info.os}"
    if info.env:
        triple += f"-{info.env}"
    return triple


class _CfgParser:
    def __init__(self, text: str, inner: str) -> None:
        self.text = text
        self.inner = inner
        self.pos = 0

    def error(self, message: str):
        raise SystemExit(f"pllvm: malformed cfg expression '{self.text}': {message}")

    def peek(self) -> str:
        if self.pos >= len(self.inner):
            return ""
        return self.inner[self.pos]

    def skip(self) -> None:
        while self.pos < len(self.inner) and self.inner[self.pos].isspace():
            self.pos += 1

    def identifier(self) -> str:
        start = self.pos
        if not self.peek() or not (self.peek().isalpha() or self.peek() == "_"):
            self.error("expected a predicate name")
        self.pos += 1
        while self.pos < len(self.inner) and (
            self.inner[self.pos].isalnum() or self.inner[self.pos] == "_"
        ):
            self.pos += 1
        return self.inner[start : self.pos]

    def string(self) -> str:
        if self.peek() != '"':
            self.error("expected a quoted value")
        self.pos += 1
        result: list[str] = []
        while self.pos < len(self.inner):
            character = self.inner[self.pos]
            self.pos += 1
            if character == '"':
                return "".join(result)
            if character == "\\":
                if self.pos >= len(self.inner):
                    self.error("unterminated escape")
                escaped = self.inner[self.pos]
                self.pos += 1
                result.append({"n": "\n", "t": "\t"}.get(escaped, escaped))
                continue
            result.append(character)
        self.error("unterminated string")

    def expression(self):
        self.skip()
        name = self.identifier()
        self.skip()
        if self.peek() == "(":
            if name not in ("all", "any", "not"):
                self.error(f"unknown predicate function '{name}'")
            self.pos += 1
            arguments = []
            self.skip()
            if self.peek() == ")":
                self.pos += 1
            else:
                while True:
                    arguments.append(self.expression())
                    self.skip()
                    if self.peek() == ",":
                        self.pos += 1
                        self.skip()
                        if self.peek() == ")":
                            self.pos += 1
                            break
                        continue
                    if self.peek() == ")":
                        self.pos += 1
                        break
                    self.error("expected ',' or ')'")
            if name == "not" and len(arguments) != 1:
                self.error("not() takes exactly one predicate")
            return (name, tuple(arguments))
        if self.peek() == "=":
            if name not in _TARGET_VALUE_KEYS:
                self.error(f"unsupported predicate '{name}'")
            self.pos += 1
            self.skip()
            return ("key", name, self.string())
        if name not in ("unix", "windows"):
            self.error(f"unsupported predicate '{name}'")
        return ("flag", name)

    def parse(self):
        self.skip()
        node = self.expression()
        self.skip()
        if self.pos != len(self.inner):
            self.error("unexpected trailing input")
        return node


def parse_cfg_expression(text: str):
    """Parse a ``cfg(...)`` target condition or report a clear error."""
    condition = str(text).strip()
    if not condition.startswith("cfg(") or not condition.endswith(")"):
        raise SystemExit(f"pllvm: malformed cfg expression '{condition}'")
    inner = condition[4:-1]
    return _CfgParser(condition, inner).parse()


def validate_target_condition(condition: str) -> None:
    """Validate a target table key without evaluating it."""
    text = str(condition).strip()
    if text.startswith("cfg"):
        parse_cfg_expression(text)
        return
    if not text or any(character.isspace() for character in text):
        raise SystemExit(f"pllvm: invalid target condition '{condition}'")
    if "(" in text or ")" in text:
        raise SystemExit(f"pllvm: malformed cfg expression '{condition}'")


def _evaluate_cfg(node, info: _TargetInfo) -> bool:
    tag = node[0]
    if tag == "all":
        return all(_evaluate_cfg(argument, info) for argument in node[1])
    if tag == "any":
        return any(_evaluate_cfg(argument, info) for argument in node[1])
    if tag == "not":
        return not _evaluate_cfg(node[1][0], info)
    if tag == "flag":
        return node[1] == info.family
    if tag == "key":
        actual = getattr(info, _TARGET_VALUE_KEYS[node[1]])
        return actual == node[2]
    raise AssertionError(f"unknown cfg node {tag}")


def target_condition_matches(condition: str, target: str | None = None) -> bool:
    """Return whether a target table key applies to the active target."""
    text = str(condition).strip()
    if text.startswith("cfg"):
        return _evaluate_cfg(parse_cfg_expression(text), _active_target_info(target))
    active = target or host_target_triple() or _fallback_host_triple()
    return text == active


def iter_dependency_declarations(document):
    """Yield every dependency declaration, including target-specific tables."""
    for kind in DEPENDENCY_KINDS:
        entries = document.get(DEPENDENCY_TABLES[kind])
        if not isinstance(entries, dict):
            continue
        for name, spec in entries.items():
            yield DependencyDeclaration(str(name), spec, kind)
    targets = document.get("target")
    if not isinstance(targets, dict):
        return
    for condition, group in targets.items():
        if not isinstance(group, dict):
            continue
        validate_target_condition(str(condition))
        for kind in DEPENDENCY_KINDS:
            entries = group.get(DEPENDENCY_TABLES[kind])
            if not isinstance(entries, dict):
                continue
            for name, spec in entries.items():
                yield DependencyDeclaration(str(name), spec, kind, str(condition))


def _merge_dependency_specs(specs: list[object]):
    if all(not isinstance(spec, dict) for spec in specs):
        return specs[0]
    dictionaries = [spec for spec in specs if isinstance(spec, dict)]
    merged = dict(dictionaries[0])
    features: list[str] = []
    for spec in dictionaries:
        for feature in spec.get("features", []):
            if str(feature) not in features:
                features.append(str(feature))
    if features:
        merged["features"] = features
    else:
        merged.pop("features", None)
    optional = all(
        isinstance(spec, dict) and spec.get("optional") is True for spec in specs
    )
    if optional:
        merged["optional"] = True
    else:
        merged.pop("optional", None)
    defaults = any(
        not isinstance(spec, dict) or spec.get("default-features", True) is not False
        for spec in specs
    )
    merged["default-features"] = defaults
    return merged


def active_dependency_declarations(
    document,
    target: str | None = None,
    include_dev: bool = False,
    include_build: bool = True,
    kinds: tuple[str, ...] | None = None,
    enabled: set[str] | None = None,
):
    """Yield declarations selected for the active target and dependency kinds."""
    allowed = set(kinds) if kinds is not None else set(DEPENDENCY_KINDS)
    for declaration in iter_dependency_declarations(document):
        if declaration.kind not in allowed:
            continue
        if not include_dev and declaration.kind == "dev":
            continue
        if not include_build and declaration.kind == "build":
            continue
        if declaration.target is not None and not target_condition_matches(
            declaration.target, target
        ):
            continue
        if (
            enabled is not None
            and isinstance(declaration.spec, dict)
            and declaration.spec.get("optional") is True
            and declaration.name not in enabled
        ):
            continue
        yield declaration


def active_dependency_map(
    document,
    target: str | None = None,
    include_dev: bool = False,
    include_build: bool = True,
    kinds: tuple[str, ...] | None = None,
    enabled: set[str] | None = None,
) -> dict[str, object]:
    """Return selected dependencies merged by name, preserving order."""
    groups: dict[str, list[object]] = {}
    for declaration in active_dependency_declarations(
        document, target, include_dev, include_build, kinds, enabled
    ):
        groups.setdefault(declaration.name, []).append(declaration.spec)
    return {name: _merge_dependency_specs(specs) for name, specs in groups.items()}


def declared_dependency_map(document, kinds: tuple[str, ...] | None = None):
    """Return every declared dependency merged by name, ignoring target keys."""
    allowed = set(kinds) if kinds is not None else set(DEPENDENCY_KINDS)
    groups: dict[str, list[object]] = {}
    for declaration in iter_dependency_declarations(document):
        if declaration.kind not in allowed:
            continue
        groups.setdefault(declaration.name, []).append(declaration.spec)
    return {name: _merge_dependency_specs(specs) for name, specs in groups.items()}


def dependency_source_signature(
    spec, owner_root: Path, name: str | None = None
) -> tuple:
    """Return the source identity used to detect conflicting declarations."""
    if isinstance(spec, str):
        return ("version", spec)
    if not isinstance(spec, dict):
        return ("unknown", repr(spec))
    actual = str(spec.get("package", name or ""))
    if "path" in spec and "git" not in spec:
        path = Path(str(spec["path"]))
        if not path.is_absolute():
            path = owner_root / path
        return ("path", actual, str(path.resolve()))
    if "git" in spec:
        return (
            "git",
            actual,
            str(spec.get("git", "")),
            str(spec.get("rev", "")),
            str(spec.get("tag", "")),
            str(spec.get("branch", "")),
            str(spec.get("path", "")),
        )
    if "version" in spec:
        return ("version", actual, str(spec["version"]))
    return ("none", actual)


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
        for declaration in iter_dependency_declarations(member_document):
            name = declaration.name
            spec = declaration.spec
            effective = spec
            if isinstance(spec, dict) and "path" in spec and "git" not in spec:
                resolved = (member / str(spec["path"])).resolve()
                if package_is_workspace_member(resolved):
                    continue
                effective = tomlkit.inline_table()
                for key, value in spec.items():
                    effective[key] = value
                effective["path"] = str(resolved)
            existing = dependencies.get(name)
            if existing is not None and dependency_source_signature(
                existing, root, name
            ) != dependency_source_signature(effective, member, name):
                raise SystemExit(
                    f"pllvm: workspace members require dependency "
                    f"'{name}' with different sources"
                )
            dependencies[name] = effective
        member_patches = member_document.get("patch", {})
        if isinstance(member_patches, dict):
            for name, spec in member_patches.items():
                patches[str(name)] = spec
    document["dependencies"] = dependencies
    document["patch"] = patches
    return document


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


def _dependency_search_roots(document: tomlkit.TOMLDocument, root: Path) -> list[Path]:
    roots: list[Path] = []
    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}
    for declaration in iter_dependency_declarations(document):
        effective, _ = _effective_dependency(
            declaration.name, declaration.spec, patches
        )
        if not isinstance(effective, dict):
            continue
        if "path" in effective and "git" not in effective:
            candidate = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            candidate = vendor_root(root) / "vendor" / declaration.name
            if effective.get("path"):
                candidate = candidate / str(effective["path"])
        else:
            continue
        if candidate.is_dir() and candidate not in roots:
            roots.append(candidate)
    return roots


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
    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}
    declarations = sorted(
        iter_dependency_declarations(document),
        key=lambda entry: (entry.name, entry.kind, entry.target or ""),
    )
    for declaration in declarations:
        effective, _ = _effective_dependency(
            declaration.name, declaration.spec, patches
        )
        if not isinstance(effective, dict):
            continue
        child = None
        if "path" in effective and "git" not in effective:
            child = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            candidate = vendor_root(root) / "vendor" / declaration.name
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
        owner_root: Path,
        owner_document: tomlkit.TOMLDocument,
        stack: tuple[Path, ...],
        include_dev: bool = False,
    ) -> None:
        for declaration in iter_dependency_declarations(owner_document):
            if declaration.kind == "dev" and not include_dev:
                continue
            name = declaration.name
            spec = declaration.spec
            effective, actual = _effective_dependency(name, spec, patches)
            if isinstance(effective, str):
                compare(name, effective, actual, owner_root)
                continue
            if not isinstance(effective, dict):
                continue
            if "path" in effective and "git" not in effective:
                target = (owner_root / str(effective["path"])).resolve()
                if package_is_workspace_member(target):
                    continue
            compare(name, effective, actual, owner_root)
            entry = entries.get(actual)
            if entry is None:
                continue
            dependency_root = None
            if "path" in effective and "git" not in effective:
                dependency_root = (owner_root / str(effective["path"])).resolve()
            elif "git" in effective:
                candidate = vendor_root(owner_root) / "vendor" / name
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

    visit(root, document, (root,), True)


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
    old_commits = load_lock_commits(root)
    if patches is None:
        patches = document.get("patch", {})
    if not isinstance(patches, dict):
        patches = {}
    lock = tomlkit.document()
    packages = tomlkit.array()
    seen: dict[str, Path] = {}
    seen_versions: set[str] = set()
    signatures: dict[str, tuple] = {}

    def signature(spec, owner_root: Path, name: str) -> tuple:
        return dependency_source_signature(spec, owner_root, name)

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

    def manifest_dependencies(package_root: Path | None) -> tuple[list, list[str]]:
        if package_root is None:
            return [], []
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            return [], []
        dependency_document = load_manifest(manifest_path)
        declarations = [
            declaration
            for declaration in iter_dependency_declarations(dependency_document)
            if declaration.kind != "dev"
        ]
        names = []
        for declaration in declarations:
            _, actual = _effective_dependency(
                declaration.name, declaration.spec, patches
            )
            names.append(actual)
        return declarations, list(dict.fromkeys(names))

    def check_signature(actual: str, spec, owner_root: Path) -> None:
        current = signature(spec, owner_root, actual)
        previous = signatures.get(actual)
        if previous is not None and previous != current:
            raise SystemExit(
                f"pllvm: package '{actual}' is required with different "
                "sources or revisions; align the revisions or use [patch]"
            )
        signatures[actual] = current

    def add_transitive(package_root: Path, dep_document, stack: tuple[Path, ...]):
        declarations, _ = manifest_dependencies(package_root)
        for declaration in declarations:
            name = declaration.name
            effective, actual = _effective_dependency(name, declaration.spec, patches)
            if isinstance(effective, str):
                continue
            check_signature(actual, effective, package_root)
            if actual in seen:
                candidate = package_root
                if isinstance(effective, dict) and "git" in effective:
                    candidate = vendor_root(package_root) / "vendor" / name
                if isinstance(effective, dict) and effective.get("path"):
                    candidate = candidate / str(effective["path"])
                candidate = candidate.resolve()
                if seen[actual] != candidate:
                    raise SystemExit(
                        f"pllvm: package '{actual}' resolves to both "
                        f"'{seen[actual]}' and '{candidate}'"
                    )
                continue
            if actual in seen_versions:
                continue
            entry, root_path = source_entry(actual, effective, package_root)
            entry["package"] = actual
            child_root = root_path
            _, child_names = manifest_dependencies(child_root)
            entry["dependencies"] = child_names
            packages.append(_to_toml(entry))
            if child_root is not None:
                seen[actual] = child_root
                child_manifest = child_root / MANIFEST
                if child_root not in stack and child_manifest.exists():
                    add_transitive(
                        child_root, load_manifest(child_manifest), (*stack, child_root)
                    )
            else:
                seen_versions.add(actual)

    for declaration in iter_dependency_declarations(document):
        name = declaration.name
        effective, actual = _effective_dependency(name, declaration.spec, patches)
        check_signature(actual, effective, root)
        if actual in seen or actual in seen_versions:
            continue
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
        else:
            seen_versions.add(actual)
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
    include_dev: bool = True,
) -> None:
    stack = stack or ()
    if owner_root in stack:
        return
    for declaration in iter_dependency_declarations(document):
        if declaration.kind == "dev" and not include_dev:
            continue
        name = declaration.name
        effective, _ = _effective_dependency(name, declaration.spec, patches)
        if not isinstance(effective, dict):
            continue
        if "git" in effective:
            dependency_root = ensure_git_dependency(
                name, effective, owner_root, offline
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
            include_dev=False,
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
    kinds: tuple[str, ...] = ("normal",),
    include_dev: bool = False,
) -> list[str]:
    if include_dev and "dev" not in kinds:
        kinds = (*kinds, "dev")
    stack = stack or ()
    if root in stack:
        return []
    stack = (*stack, root)
    manifest_path = root / MANIFEST
    if not manifest_path.exists():
        return []
    document = load_manifest(manifest_path)
    allowed = enabled.get(root.resolve()) if enabled else None
    if allowed is None and (enabled is None or root.resolve() not in enabled):
        from .features import resolve_features

        allowed = resolve_features(
            document,
            target=target,
            include_dev="dev" in kinds,
        ).enabled_dependencies
    selected = active_dependency_map(
        document,
        target=target,
        include_dev="dev" in kinds,
        include_build=False,
        kinds=kinds,
        enabled=allowed,
    )
    objects: list[str] = []
    for name, spec in selected.items():
        effective, _ = _effective_dependency(name, spec, patches)
        if not isinstance(effective, dict):
            continue
        if "path" in effective and "git" not in effective:
            dependency_root = (root / str(effective["path"])).resolve()
        elif "git" in effective:
            dependency_root = vendor_root(root) / "vendor" / name
            if effective.get("path"):
                dependency_root = dependency_root / str(effective["path"])
        else:
            continue
        if not dependency_root.exists():
            continue
        objects.extend(
            dependency_library_objects(
                dependency_root,
                profile,
                target,
                patches,
                stack,
                enabled,
                ("normal",),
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
    kinds: tuple[str, ...] = ("normal",),
    skip_packages: set[str] | None = None,
    include_dev: bool = False,
) -> list[str]:
    if include_dev and "dev" not in kinds:
        kinds = (*kinds, "dev")
    flags: list[str] = []
    root_patches = patches if patches is not None else document.get("patch", {})
    if not isinstance(root_patches, dict):
        root_patches = {}
    seen: dict[str, Path] = {}
    skipped = skip_packages or set()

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
        owner_kinds: tuple[str, ...],
    ) -> None:
        allowed = enabled.get(owner_root.resolve()) if enabled else None
        if allowed is None and (enabled is None or owner_root.resolve() not in enabled):
            from .features import resolve_features

            allowed = resolve_features(
                owner_document,
                target=target,
                include_dev="dev" in owner_kinds,
            ).enabled_dependencies
        selected = active_dependency_map(
            owner_document,
            target=target,
            include_dev="dev" in owner_kinds,
            include_build=False,
            kinds=owner_kinds,
            enabled=allowed,
        )
        for name, spec in selected.items():
            effective, actual = _effective_dependency(name, spec, patches)
            if isinstance(effective, str):
                continue
            if not isinstance(effective, dict):
                raise SystemExit(
                    f"pllvm: dependency '{name}' must be a string or table"
                )
            if actual in skipped:
                continue
            package_root = _dependency_root(owner_root, name, effective, offline)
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
            visit(
                package_root,
                dependency_document,
                patches,
                (*stack, package_root),
                ("normal",),
            )

    visit(root, document, root_patches, (root,), kinds)
    return flags
