"""Export packages as LLVM IR and Makefiles."""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

from .dependencies import (
    _dependency_root,
    _effective_dependency,
    _workspace_lock_document,
    ensure_lock,
    fetch_dependency_graph,
)
from .features import (
    FeatureSelection,
    _feature_cfgs,
    plan_feature_graph,
    plan_workspace_features,
    resolve_features,
)
from .manifest import validate_manifest
from .profiles import _profile_cfg_flags, resolve_profile
from .targets import (
    DEFAULT_TARGET_DIR,
    Target,
    _filter_required_features,
    _module_codegen_flags,
    _module_codegen_settings,
    _module_name,
    _module_search_dirs,
    _support_sources,
    collect_targets,
    workspace_selection,
)
from .workspace import (
    MANIFEST,
    compiler,
    find_manifest,
    load_manifest,
    workspace_root_for_package,
)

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
    package.targets = _filter_required_features(all_targets, selection.active)[0]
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
    build_config = document.get("build", {})
    if isinstance(build_config, dict):
        deployment_target = build_config.get("deployment-target")
        if deployment_target:
            flags.extend(["--deployment-target", str(deployment_target)])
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
        rpaths = build.get("rpath", [])
        if isinstance(rpaths, str):
            rpaths = [rpaths]
        for rpath in rpaths:
            flag = f"-Wl,-rpath,{rpath}"
            if flag not in ldflags:
                ldflags.append(flag)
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
