"""Package targets and module compilation units."""

from __future__ import annotations

import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import threading
from pathlib import Path

from .workspace import (
    MANIFEST,
    compiler,
    host_executable,
    load_manifest,
    package_name_for,
    package_output_dir,
    resolve_manifest,
    workspace_default_members,
    workspace_members,
    workspace_root_for_package,
)

TARGET_KINDS = ("lib", "bin", "test", "bench", "example")

# Artifacts a library target can produce. "lib" is the internal object that
# package binaries link; the others are linkable outputs.
CRATE_TYPES = ("lib", "staticlib", "dylib")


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
    __slots__ = (
        "crate_types",
        "harness",
        "kind",
        "lib_test",
        "name",
        "required_features",
        "source",
        "subsystem",
    )

    def __init__(
        self,
        name: str,
        kind: str,
        source: Path,
        required_features: tuple[str, ...] = (),
        crate_types: tuple[str, ...] = ("lib",),
        subsystem: str | None = None,
        harness: bool | None = None,
        lib_test: bool = False,
    ) -> None:
        self.name = name
        self.kind = kind
        self.source = source
        self.required_features = required_features
        self.crate_types = crate_types
        self.subsystem = subsystem
        self.harness = harness
        self.lib_test = lib_test

    @property
    def is_library(self) -> bool:
        return self.kind == "lib"

    def __repr__(self) -> str:
        return f"Target({self.kind}:{self.name})"


def parse_crate_types(entry: dict, name: str) -> tuple[str, ...]:
    """Validate the [lib] crate-type field and return the artifact kinds."""
    value = entry.get("crate-type", "lib")
    if isinstance(value, str):
        values = [value]
    elif isinstance(value, list) and all(isinstance(item, str) for item in value):
        values = list(value)
    else:
        raise SystemExit(
            f"pllvm: lib target '{name}' crate-type must be a string or a list "
            "of strings"
        )
    if not values:
        raise SystemExit(f"pllvm: lib target '{name}' crate-type must not be empty")
    kinds: list[str] = []
    for item in values:
        if item not in CRATE_TYPES:
            raise SystemExit(
                f"pllvm: lib target '{name}' has unknown crate-type '{item}'; "
                "expected one of lib, staticlib, or dylib"
            )
        if item in kinds:
            raise SystemExit(
                f"pllvm: lib target '{name}' has duplicate crate-type '{item}'"
            )
        kinds.append(item)
    return tuple(kinds)


def target_platform(target: str | None) -> str:
    """Classify an explicit target triple, or the host when none is given."""
    if target:
        lower = target.lower()
        if any(word in lower for word in ("windows", "msvc", "mingw")):
            return "windows"
        if any(word in lower for word in ("darwin", "apple")):
            return "darwin"
        return "unix"
    if os.name == "nt":
        return "windows"
    if sys.platform == "darwin":
        return "darwin"
    return "unix"


def library_artifact_name(name: str, crate_type: str, platform: str) -> str | None:
    """Return the conventional artifact name, or None for the internal lib."""
    if crate_type == "staticlib":
        return f"{name}.lib" if platform == "windows" else f"lib{name}.a"
    if crate_type == "dylib":
        if platform == "windows":
            return f"{name}.dll"
        if platform == "darwin":
            return f"lib{name}.dylib"
        return f"lib{name}.so"
    return None


def library_artifact_path(
    output_dir: Path, target: Target, crate_type: str, platform: str
) -> Path:
    name = library_artifact_name(target.name, crate_type, platform)
    if name is None:
        raise ValueError(f"crate type '{crate_type}' has no library artifact")
    return output_dir / name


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


_TEST_MAIN = re.compile(r"\bdefine\b[^@\n]*@main\s*\(", re.MULTILINE)


def _infer_harness(kind: str, entry: dict, source: Path) -> bool:
    """Return whether a test target uses the generated test harness.

    Cargo defaults test targets to a harness. pllvm also has older executable
    test targets with their own main, so an explicit harness field wins, then
    a source-level #[test] or @main decides. Targets with neither keep the
    Cargo default (harness enabled).
    """
    if kind != "test":
        return False
    value = entry.get("harness")
    if value is not None:
        if not isinstance(value, bool):
            raise SystemExit(
                f"pllvm: test target '{entry.get('name', source.stem)}' "
                "harness must be a boolean"
            )
        return value
    try:
        text = source.read_text(errors="ignore")
    except OSError:
        return True
    if re.search(r"^\s*#\[test\]", text, re.MULTILINE):
        return True
    return not _TEST_MAIN.search(text)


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
        targets.append(
            Target(
                source.stem,
                kind,
                source,
                harness=_infer_harness(kind, {}, source),
            )
        )
    for entry in sorted(directory.iterdir()):
        if not entry.is_dir():
            continue
        main = entry / "main.pll"
        if main.exists():
            targets.append(
                Target(
                    entry.name,
                    kind,
                    main,
                    harness=_infer_harness(kind, {}, main),
                )
            )
    return targets


def collect_targets(
    document,
    root: Path,
    include_auto: bool = True,
    kinds: tuple[str, ...] = TARGET_KINDS,
    include_lib_test: bool = False,
) -> list[Target]:
    """Return the manifest's targets, including auto-discovered ones."""
    package = document.get("package", {})
    package_name = str(package.get("name", root.name))
    targets: list[Target] = []
    lib_target: Target | None = None
    if "lib" in kinds:
        lib = document.get("lib")
        if isinstance(lib, dict):
            name = str(lib.get("name", package_name))
            if "subsystem" in lib:
                raise SystemExit(f"pllvm: lib target '{name}' cannot set subsystem")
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
                lib_target = Target(
                    name,
                    "lib",
                    source,
                    crate_types=parse_crate_types(lib, name),
                )
                targets.append(lib_target)
        elif include_auto:
            source = root / "src" / "lib.pll"
            if source.exists():
                lib_target = Target(package_name, "lib", source)
                targets.append(lib_target)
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
            subsystem = entry.get("subsystem")
            if subsystem is not None:
                if kind != "bin":
                    raise SystemExit(
                        f"pllvm: {kind} target '{name}' cannot set subsystem"
                    )
                if subsystem not in ("console", "windows"):
                    raise SystemExit(
                        f"pllvm: bin target '{name}' subsystem must be "
                        '"console" or "windows"'
                    )
            explicit_sources.add(source.resolve())
            explicit_names.add(name)
            targets.append(
                Target(
                    name,
                    kind,
                    source,
                    tuple(str(item) for item in required),
                    subsystem=subsystem,
                    harness=_infer_harness(kind, entry, source),
                )
            )
        if include_auto:
            for target in _discover_targets(root, kind, package_name):
                if target.source.resolve() in explicit_sources:
                    continue
                if target.name in explicit_names:
                    continue
                targets.append(target)
    if include_lib_test and "test" in kinds and lib_target is not None:
        targets.append(
            Target(
                lib_target.name,
                "test",
                lib_target.source,
                harness=True,
                lib_test=True,
            )
        )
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
        return getattr(args, "command", "") in ("build", "check", "run", "ubi")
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
        if getattr(args, "command", "") in ("build", "check", "run", "ubi"):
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
    if command == "test":
        requested_test = getattr(args, "test_name", None)
        want_lib = bool(getattr(args, "lib", False))
        want_tests = bool(getattr(args, "tests", False))
        want_all = bool(getattr(args, "all_targets", False))
        include_lib = want_lib or (not want_tests and not requested_test) or want_all
        selected_targets = collect_targets(document, root, include_lib_test=include_lib)
        lib_tests = [target for target in selected_targets if target.lib_test]
        tests = [
            target
            for target in selected_targets
            if target.kind == "test" and not target.lib_test
        ]
        selected: list[Target] = []
        if requested_test:
            selected = [target for target in tests if target.name == requested_test]
            if not selected:
                raise SystemExit(f"pllvm: no test target named '{requested_test}'")
        elif want_tests or want_all or not want_lib:
            selected = tests
        if want_lib or want_all or (not want_tests and not requested_test):
            selected = [*lib_tests, *selected]
        if not selected:
            return []
        normal_lib = [target for target in selected_targets if target.kind == "lib"]
        return [*normal_lib, *selected]
    if command == "bench":
        name = getattr(args, "name", None)
        if name:
            selected = []
            for target in all_targets:
                if target.kind == "bench" and target.name == name:
                    selected = [target]
                    break
            if not selected:
                raise SystemExit(f"pllvm: no bench target named '{name}'")
        else:
            selected = [target for target in all_targets if target.kind == "bench"]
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
        command in ("build", "check", "ubi")
        and not selected
        and not (getattr(args, "tests", False) or getattr(args, "benches", False))
    ):
        raise SystemExit("pllvm: manifest has no selected targets")
    return selected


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
    env: dict[str, str] | None = None,
    emit_llvm_text: bool = False,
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
    suffix = ".ll" if emit_llvm_text else ".o"
    expected = {
        _module_artifact_path(prebuilt, package_name, modules[path], suffix)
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
            object_path = _module_artifact_path(prebuilt, package_name, module, suffix)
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
                "--emit-llvm-text" if emit_llvm_text else "--emit-obj",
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
                return subprocess.run(command, capture_output=True, text=True, env=env)
            with slots:
                return subprocess.run(command, capture_output=True, text=True, env=env)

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
    manifest = resolve_manifest(args, start)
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
