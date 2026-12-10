"""Package build pipeline."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import threading
from pathlib import Path

from .build_scripts import (
    BuildContext,
    apply_build_script_result,
    load_build_script_cache,
    resolve_build_python,
    run_build_script,
    save_build_script_cache,
)
from .config import apply_environment, target_settings
from .dependencies import (
    _effective_dependency,
    _workspace_lock_document,
    active_dependency_map,
    artifact_cache_path,
    dependency_flags,
    dependency_library_objects,
    ensure_git_dependency,
    ensure_lock,
    fetch_dependency_graph,
    prepare_dependency_api,
)
from .features import (
    FeatureSelection,
    _feature_cfgs,
    dependency_feature_requests,
    plan_feature_graph,
    plan_workspace_features,
    resolve_features,
)
from .manifest import validate_manifest
from .profiles import _profile_cfg_flags, resolve_profile
from .progress import BuildProgress
from .remarks import _remark_options
from .targets import (
    DEFAULT_TARGET_DIR,
    TARGET_KINDS,
    Target,
    _module_codegen_flags,
    _module_codegen_settings,
    _module_search_dirs,
    _support_sources,
    collect_targets,
    library_artifact_path,
    precompile_sources,
    prepare_package_api,
    select_targets,
    target_output_path,
    target_platform,
    workspace_selection,
)
from .workspace import (
    MANIFEST,
    compiler,
    find_manifest,
    host_target_triple,
    library_root,
    load_manifest,
    package_name_for,
    package_output_dir,
    package_start,
    target_directory,
    workspace_root_for_package,
)


class BuildState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.built: set[Path] = set()
        self.building: dict[Path, threading.Event] = {}
        self.failed: dict[Path, BaseException] = {}
        self.packages: dict[str, Path] = {}
        self.feature_plans: dict[Path, FeatureSelection] | None = None
        self.slots: threading.BoundedSemaphore | None = None
        self.progress: BuildProgress | None = None

    def limiter(self, jobs: int) -> threading.BoundedSemaphore:
        with self.lock:
            if self.slots is None:
                self.slots = threading.BoundedSemaphore(max(1, int(jobs)))
            return self.slots


class _QuietTask:
    def start(self) -> None:
        pass

    def finish(self, status: str) -> None:
        pass


class _JsonProgress:
    """Keep the human progress line out of JSON message streams."""

    verbose = False

    def add(self, label: str) -> _QuietTask:
        return _QuietTask()

    def clear(self) -> None:
        pass


def _json_messages(args: argparse.Namespace) -> bool:
    return getattr(args, "message_format", "human") == "json"


def _emit_message(args: argparse.Namespace, payload: dict) -> None:
    if _json_messages(args):
        print(json.dumps(payload, sort_keys=True), flush=True)


def _status_message(args: argparse.Namespace, message: str) -> None:
    if getattr(args, "quiet", False):
        return
    if _json_messages(args):
        print(message, file=sys.stderr, flush=True)
    else:
        print(message, flush=True)


def _target_message(target: Target) -> dict:
    return {
        "name": target.name,
        "kind": ["lib"] if target.is_library else [target.kind],
        "src_path": str(target.source),
    }


def _dev_dependencies_enabled(args: argparse.Namespace) -> bool:
    """Return whether selected targets can use dev-dependencies."""
    if getattr(args, "command", "") in ("test", "bench"):
        return True
    if any(
        getattr(args, name, False)
        for name in ("tests", "benches", "examples", "all_targets")
    ):
        return True
    if any(
        getattr(args, name, None) for name in ("test_name", "bench_name", "example")
    ):
        return True
    for value in getattr(args, "check_files", None) or []:
        if any(part in ("tests", "benches", "examples") for part in Path(value).parts):
            return True
    return False


def _package_message_id(document, root: Path) -> str:
    package = document.get("package", {})
    name = str(package.get("name", root.name))
    version = str(package.get("version", "0.0.0"))
    return f"{name} {version} (path+file://{root})"


def _build_progress(state: BuildState, args: argparse.Namespace) -> BuildProgress:
    if state.progress is None:
        if _json_messages(args) or getattr(args, "quiet", False):
            state.progress = _JsonProgress()
        else:
            state.progress = BuildProgress(verbose=getattr(args, "verbose", False))
    return state.progress


def _finish_build(args: argparse.Namespace, status: int, root: Path) -> int:
    if _json_messages(args) and (
        getattr(args, "emit_build_finished", False)
        or getattr(args, "build_state", None) is None
    ):
        _emit_message(
            args,
            {
                "reason": "build-finished",
                "success": status == 0,
                "target_directory": str(target_directory(root)),
            },
        )
    return status


def command_build(args: argparse.Namespace) -> int:
    root_override = getattr(args, "root", None)
    start = Path(root_override) if root_override else package_start(args)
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
            _build_progress(state, args)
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
                            include_dev=_dev_dependencies_enabled(args),
                            target=getattr(args, "target", None),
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
                nested.emit_build_finished = False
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
            return _finish_build(
                args, 0 if all(result == 0 for result in results) else 1, workspace
            )
    root = find_manifest(start).parent
    stack = tuple(getattr(args, "build_stack", ()))
    if root in stack:
        raise SystemExit(f"pllvm: dependency cycle at '{root}'")
    state = getattr(args, "build_state", None)
    if state is None:
        state = BuildState()
    _build_progress(state, args)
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
    return _finish_build(args, result, root)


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


def _write_build_metadata(
    output_dir: Path,
    root: Path,
    profile_config: dict,
    targets: dict[str, str],
    headers: dict[str, str],
    interfaces: dict[str, str],
    artifacts: dict[str, dict[str, str]] | None = None,
) -> None:
    metadata: dict[str, object] = {
        "targets": targets,
        "headers": headers,
        "interfaces": interfaces,
    }
    if artifacts:
        metadata["artifacts"] = artifacts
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


def _native_c_flags(
    document: dict,
    root: Path,
    target: str,
    profile_config: dict,
    release: bool,
) -> list[str]:
    """Flags shared by the C sources a package builds natively."""
    flags: list[str] = []
    if target:
        flags.extend(["-target", target])
    build_config = document.get("build", {})
    deployment_target = (
        build_config.get("deployment-target")
        if isinstance(build_config, dict)
        else None
    )
    if deployment_target and target_platform(target or None) == "darwin":
        flags.append(f"-mmacosx-version-min={deployment_target}")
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
    opt_level = profile_config.get("opt-level")
    if opt_level is not None:
        flags.append(f"-O{opt_level}")
    elif release:
        flags.append("-O2")
    debug = profile_config.get("debug")
    if debug is True or debug == "full":
        flags.append("-g")
    return flags


def _build_c_source_objects(
    document: dict,
    root: Path,
    args: argparse.Namespace,
    profile_config: dict,
    cache_dir: Path,
    environment: dict[str, str] | None = None,
) -> list[str]:
    """Compile [build].sources C files and return the object paths."""
    build_config = document.get("build", {})
    if not isinstance(build_config, dict):
        return []
    entries = build_config.get("sources", [])
    if isinstance(entries, str):
        entries = [entries]
    if not entries:
        return []
    clang = os.environ.get("PLLVM_CLANG") or shutil.which("clang")
    if not clang:
        raise SystemExit("pllvm: [build].sources requires clang; set PLLVM_CLANG")
    target = getattr(args, "target", None) or host_target_triple()
    platform = target_platform(target)
    common = ["-c"]
    common.extend(
        _native_c_flags(
            document,
            root,
            target,
            profile_config,
            bool(getattr(args, "release", False)),
        )
    )
    if platform == "windows":
        debug = profile_config.get("debug")
        if debug is True or debug == "full":
            common.append("-gcodeview")
    objects_dir = cache_dir / "c"
    objects_dir.mkdir(parents=True, exist_ok=True)
    objects: list[str] = []
    for entry in entries:
        source = Path(str(entry))
        if not source.is_absolute():
            source = root / source
        if source.suffix.lower() != ".c" or not source.is_file():
            raise SystemExit(
                f"pllvm: [build].sources entry '{entry}' is not a local C source"
            )
        object_path = objects_dir / f"{source.stem}.o"
        result = subprocess.run(
            [clang, str(source), "-o", str(object_path), *common], env=environment
        )
        if result.returncode != 0:
            raise SystemExit(f"pllvm: failed to compile C source '{source}'")
        objects.append(str(object_path))
    return objects


def _find_resource_compiler() -> str:
    for variable in ("PLLVM_RC", "RC"):
        candidate = os.environ.get(variable)
        if candidate:
            return candidate
    candidate = shutil.which("llvm-rc")
    if candidate:
        return candidate
    clang = os.environ.get("PLLVM_CLANG") or shutil.which("clang")
    if clang:
        suffix = ".exe" if os.name == "nt" else ""
        sibling = Path(clang).parent / f"llvm-rc{suffix}"
        if sibling.is_file():
            return str(sibling)
    candidate = shutil.which("rc")
    if candidate:
        return candidate
    raise SystemExit("pllvm: cannot find a resource compiler; set PLLVM_RC")


def _build_resource_objects(
    document: dict,
    root: Path,
    args: argparse.Namespace,
    cache_dir: Path,
    environment: dict[str, str] | None = None,
) -> list[str]:
    """Compile [build].resources resource scripts and return the .res paths."""
    build_config = document.get("build", {})
    if not isinstance(build_config, dict):
        return []
    entries = build_config.get("resources", [])
    if isinstance(entries, str):
        entries = [entries]
    if not entries:
        return []
    if target_platform(getattr(args, "target", None)) != "windows":
        raise SystemExit(
            "pllvm: [build].resources is only supported for Windows targets"
        )
    compiler = _find_resource_compiler()
    include_dirs: list[str] = []
    c_config = document.get("c", {})
    if isinstance(c_config, dict):
        for directory in c_config.get("include-dirs", []):
            path = Path(str(directory))
            if not path.is_absolute():
                path = root / path
            include_dirs.append(str(path))
    objects_dir = cache_dir / "res"
    objects_dir.mkdir(parents=True, exist_ok=True)
    objects: list[str] = []
    for entry in entries:
        source = Path(str(entry))
        if not source.is_absolute():
            source = root / source
        if source.suffix.lower() != ".rc" or not source.is_file():
            raise SystemExit(
                f"pllvm: [build].resources entry '{entry}' is not a local resource "
                "script"
            )
        object_path = objects_dir / f"{source.stem}.res"
        command = [compiler, "/FO", str(object_path)]
        for directory in include_dirs:
            command.extend(["/I", directory])
        command.append(str(source))
        result = subprocess.run(command, env=environment)
        if result.returncode != 0:
            raise SystemExit(f"pllvm: failed to compile resource script '{source}'")
        objects.append(str(object_path))
    return objects


def _without_lto(flags: list[str]) -> list[str]:
    """Drop LTO options; library artifacts link native objects."""
    result: list[str] = []
    index = 0
    while index < len(flags):
        if flags[index] in ("--lto", "-lto") and index + 1 < len(flags):
            index += 2
            continue
        result.append(flags[index])
        index += 1
    return result


def _build_test_harness(
    args: argparse.Namespace,
    cache_dir: Path,
    environment: dict[str, str],
) -> Path:
    """Compile the shared test harness object for the current target."""
    source = library_root() / "test" / "harness.pll"
    output = cache_dir / "test" / "harness.o"
    output.parent.mkdir(parents=True, exist_ok=True)
    command = [
        compiler(),
        str(source),
        "--test",
        "--module-path",
        "pllvm.test.harness",
        "--emit-obj",
        "-o",
        str(output),
        "--cache-dir",
        str(cache_dir / "test" / "harness-cache"),
    ]
    if getattr(args, "target", None):
        command.extend(["--target", args.target])
    settings = target_settings(getattr(args, "config", None), args.target)
    command.extend(settings.compile_flags)
    color = getattr(args, "color", None)
    if color and color != "auto":
        command.extend(["--color", color])
    result = subprocess.run(command, env=environment)
    if result.returncode != 0 or not output.exists():
        raise SystemExit("pllvm: failed to build the test harness")
    return output


def _build_library_artifacts(
    target: Target,
    objects: list[str],
    flags: list[str],
    output_dir: Path,
    platform: str,
    progress: BuildProgress,
    ar: str | None = None,
    environment: dict[str, str] | None = None,
) -> dict[str, Path] | None:
    """Link a library target's static or shared artifacts."""
    artifacts: dict[str, Path] = {}
    for crate_type in target.crate_types:
        if crate_type == "lib":
            continue
        artifact = library_artifact_path(output_dir, target, crate_type, platform)
        artifact.parent.mkdir(parents=True, exist_ok=True)
        if crate_type == "staticlib" and ar:
            artifact.unlink(missing_ok=True)
            archive_objects = list(objects)
            for index, argument in enumerate(flags):
                if argument != "--link-object" or index + 1 >= len(flags):
                    continue
                path = flags[index + 1]
                if path not in archive_objects:
                    archive_objects.append(path)
            command = [ar, "rcs", str(artifact), *archive_objects]
            if progress.verbose:
                print(" ".join(command), flush=True)
            progress.clear()
            result = subprocess.run(command, env=environment)
            if result.returncode != 0:
                return None
            if not artifact.exists():
                raise SystemExit(
                    f"pllvm: library artifact '{artifact}' was not produced"
                )
            artifacts[crate_type] = artifact
            continue
        command = [compiler()]
        if crate_type == "staticlib":
            command.append("--static-lib")
        else:
            command.append("--shared")
        command.extend(["-o", str(artifact)])
        for path in objects:
            command.extend(["--link-object", str(path)])
        # The shared command forwards the link inputs from the build flags,
        # including dependency objects and local build inputs. The static
        # command archives the same objects, so both artifacts can be consumed
        # without linking the dependencies again.
        command.extend(_without_lto(flags))
        if progress.verbose:
            print(" ".join(command), flush=True)
        progress.clear()
        result = subprocess.run(command, env=environment)
        if result.returncode != 0:
            return None
        if not artifact.exists():
            raise SystemExit(f"pllvm: library artifact '{artifact}' was not produced")
        artifacts[crate_type] = artifact
        if crate_type == "dylib" and platform == "windows":
            import_library = Path(str(artifact) + ".lib")
            if import_library.exists():
                artifacts["importlib"] = import_library
    return artifacts


def _dsym_path(output: Path) -> Path:
    return output.with_name(output.name + ".dSYM")


def _sync_dsym(source: Path, destination: Path) -> None:
    """Copy or remove a .dSYM alongside a cached or newly built output."""
    if source.is_dir():
        if destination.is_dir():
            shutil.rmtree(destination)
        elif destination.exists():
            destination.unlink()
        shutil.copytree(source, destination)
    elif destination.is_dir():
        shutil.rmtree(destination)


def _build_package(args: argparse.Namespace, state: BuildState, root: Path) -> int:
    progress = _build_progress(state, args)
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
            include_dev=_dev_dependencies_enabled(args),
            target=getattr(args, "target", None),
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
            target=getattr(args, "target", None),
            include_dev=_dev_dependencies_enabled(args),
        )
    enabled_by_root = {path: plan.enabled_dependencies for path, plan in plans.items()}

    output_dir = package_output_dir(root, profile, args.target)
    output_dir.mkdir(parents=True, exist_ok=True)
    jobs = getattr(args, "jobs", None) or min(32, os.cpu_count() or 1)
    slots = state.limiter(jobs)
    include_dev = _dev_dependencies_enabled(args)

    def dependency_roots(
        kinds: tuple[str, ...], feature_aware: bool
    ) -> list[tuple[Path, str, object, str | None]]:
        roots: list[tuple[Path, str, object, str | None]] = []
        for kind in kinds:
            selected = active_dependency_map(
                document,
                target=args.target,
                include_dev=kind == "dev",
                include_build=kind == "build",
                kinds=(kind,),
                enabled=selection.enabled_dependencies if feature_aware else None,
            )
            for name, spec in selected.items():
                effective, _ = _effective_dependency(name, spec, patches)
                if not isinstance(effective, dict):
                    continue
                if "git" in effective:
                    dependency_root = ensure_git_dependency(
                        name, effective, root, offline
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
                child_target = None if kind == "build" else args.target
                roots.append((dependency_root, name, effective, child_target))
        return roots

    dependencies_roots = dependency_roots(("normal",), True)
    dev_roots = dependency_roots(("dev",), True) if include_dev else []
    build_roots = dependency_roots(("build",), False)
    build_dependency_roots = list(dict.fromkeys(entry[0] for entry in build_roots))
    jobs_by_root: dict[tuple[Path, str | None], dict] = {}
    for dependency_root, name, spec, child_target in (
        dependencies_roots + dev_roots + build_roots
    ):
        key = (dependency_root.resolve(), child_target)
        job = jobs_by_root.get(key)
        if job is None:
            job = {
                "root": dependency_root,
                "target": child_target,
                "specs": [],
            }
            jobs_by_root[key] = job
        job["specs"].append((name, spec))
    stack = tuple(getattr(args, "build_stack", ()))
    if jobs_by_root:
        with concurrent.futures.ThreadPoolExecutor(
            max_workers=max(1, int(jobs))
        ) as executor:
            futures = []
            for job in jobs_by_root.values():
                dependency_root = job["root"]
                features: list[str] = []
                defaults = False
                for name, spec in job["specs"]:
                    requested, requested_defaults = dependency_feature_requests(
                        spec, selection, name
                    )
                    for feature in requested:
                        if feature not in features:
                            features.append(feature)
                    defaults = defaults or requested_defaults
                nested = argparse.Namespace(
                    command="build",
                    release=args.release,
                    profile=getattr(args, "profile", None),
                    target=job["target"],
                    offline=getattr(args, "offline", False),
                    jobs=getattr(args, "jobs", None),
                    python=getattr(args, "python", None),
                    verbose=getattr(args, "verbose", False),
                    quiet=getattr(args, "quiet", False),
                    color=getattr(args, "color", None),
                    message_format=getattr(args, "message_format", "human"),
                    config=getattr(args, "config", None),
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
    for dependency_root in dict.fromkeys(
        entry[0] for entry in dependencies_roots + dev_roots
    ):
        prepare_dependency_api(dependency_root, profile, args.target)
    normal_flags = dependency_flags(
        document,
        root,
        profile,
        args.target,
        offline,
        patches,
        enabled_by_root,
        kinds=("normal",),
    )
    flags = list(normal_flags)
    normal_objects = dependency_library_objects(
        root,
        profile,
        args.target,
        patches,
        None,
        enabled_by_root,
        kinds=("normal",),
    )
    for object_path in normal_objects:
        flags.extend(["--link-object", object_path])
    normal_packages = {
        normal_flags[index + 1].split("=", 1)[0]
        for index, argument in enumerate(normal_flags)
        if argument == "--package" and index + 1 < len(normal_flags)
    }
    dev_flags: list[str] = []
    dev_objects: list[str] = []
    if include_dev:
        dev_flags = dependency_flags(
            document,
            root,
            profile,
            args.target,
            offline,
            patches,
            enabled_by_root,
            kinds=("dev",),
            skip_packages=normal_packages,
        )
        dev_objects = [
            object_path
            for object_path in dependency_library_objects(
                root,
                profile,
                args.target,
                patches,
                None,
                enabled_by_root,
                kinds=("dev",),
            )
            if object_path not in normal_objects
        ]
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
    config = getattr(args, "config", None)
    settings = target_settings(config, args.target)
    flags.extend(settings.compile_flags)
    if settings.linker and not check_mode:
        flags.extend(["--link-arg", f"--ld-path={settings.linker}"])
    color = getattr(args, "color", None) or (
        config.color if config is not None else None
    )
    if color and color != "auto":
        flags.extend(["--color", color])
    error_format = getattr(args, "error_format", None)
    if error_format and error_format != "human":
        flags.extend(["--error-format", error_format])
    environment = _build_environment(
        document, root, profile, profile_config, args.target, jobs
    )
    environment = apply_environment(environment, config)
    environment["PLLVM_OUT_DIR"] = str(output_dir)
    check_flags = ["--check"] if check_mode else []
    remark_options = _remark_options(args)
    if not check_mode:
        for path in _build_c_source_objects(
            document, root, args, profile_config, cache_dir, environment
        ):
            flags.extend(["--link-object", path])
        for path in _build_resource_objects(
            document, root, args, cache_dir, environment
        ):
            flags.extend(["--link-arg", "-Xlinker", "--link-arg", path])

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
            if progress.verbose:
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
        deployment_target = build_config.get("deployment-target")
        if deployment_target:
            flags.extend(["--deployment-target", str(deployment_target)])
        rpaths = build_config.get("rpath", [])
        if isinstance(rpaths, str):
            rpaths = [rpaths]
        for rpath in rpaths:
            flags.extend(["--rpath", str(rpath)])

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
    build_dependency_dirs: dict[str, str] = {}
    for build_root in build_dependency_roots:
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
                "subsystem": target.subsystem,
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
            _status_message(args, f"build script {build_script} is up to date")
            apply_build_script_result(context, cached)
        else:
            _status_message(args, f"running build script {build_script}")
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
            _write_build_metadata(
                output_dir,
                root,
                profile_config,
                context.built,
                context.headers,
                context.interfaces,
            )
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

    emit_llvm_text = bool(
        getattr(args, "emit_llvm_text", False) or getattr(args, "ubi", False)
    )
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
        env=environment,
        emit_llvm_text=emit_llvm_text,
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
        kind_flags = flags + dev_flags if include_dev else flags
        status = precompile_sources(
            root,
            package_name,
            sources,
            root / DEFAULT_TARGET_DIR[kind],
            kind_flags + check_flags,
            cache_dir / f"prebuilt-{kind}s",
            jobs,
            flat_stem=False,
            slots=slots,
            document=document,
            env=environment,
            emit_llvm_text=emit_llvm_text,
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

    platform = target_platform(getattr(args, "target", None))
    harness_object: Path | None = None

    def _build_target(
        target: Target, group_flags: list[str]
    ) -> tuple[int, Path | None, Path | None, bool]:
        name = target.name
        source = target.source
        is_library_target = target.is_library
        library_source = is_library_target or target.lib_test
        module_path = (
            package_name if library_source else f"{package_name}.{source.stem}"
        )
        target_flags = list(group_flags)
        if target.kind == "test" and target.harness:
            if harness_object is None:
                raise SystemExit("pllvm: test harness was not built")
            target_flags.extend(["--test", "--link-object", str(harness_object)])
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
                *target_flags,
                *module_flags,
                *remark_options,
            ]
            if is_library_target:
                interface = output_dir / "cache" / f"{name}.plli"
                interface.parent.mkdir(parents=True, exist_ok=True)
                command.extend(["--emit-interface", str(interface)])
            if progress.verbose:
                print(" ".join(command), flush=True)
            progress.clear()
            with slots:
                result = subprocess.run(command, env=environment)
            return result.returncode, output, None, False
        before = {path: path.stat().st_mtime_ns for path in include_dir.glob("*.h")}
        artifact = artifact_cache_path(
            root, profile, args.target, name, source, target_flags, profile_config
        )
        if artifact.is_dir() and not remark_options and not emit_llvm_text:
            cached_output = artifact / "output"
            if cached_output.exists():
                shutil.copy2(cached_output, output)
                _sync_dsym(
                    artifact / _dsym_path(output).name,
                    _dsym_path(output),
                )
                for dwo in artifact.glob("*.dwo"):
                    shutil.copy2(dwo, output.parent / dwo.name)
                for pdb in artifact.glob("*.pdb"):
                    shutil.copy2(pdb, output.parent / pdb.name)
                for header in artifact.glob("*.h"):
                    shutil.copy2(header, include_dir / header.name)
                if is_library_target:
                    cached_interface = artifact / f"{name}.plli"
                    if cached_interface.exists():
                        interface = output_dir / "cache" / f"{name}.plli"
                        interface.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(cached_interface, interface)
                headers = list(artifact.glob("*.h"))
                header = include_dir / (headers[0].name if headers else f"{name}.h")
                return 0, output, header, True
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
            *target_flags,
            *module_flags,
            *remark_options,
        ]
        if emit_llvm_text:
            command.insert(2, "--emit-llvm-text")
        elif is_library_target:
            command.insert(2, "--emit-obj")
        if is_library_target:
            interface = output_dir / "cache" / f"{name}.plli"
            interface.parent.mkdir(parents=True, exist_ok=True)
            command.extend(["--emit-interface", str(interface)])
        if target.subsystem and platform == "windows":
            command.extend(["--subsystem", target.subsystem])
        if progress.verbose:
            print(" ".join(command), flush=True)
        progress.clear()
        with slots:
            result = subprocess.run(command, env=environment)
        if result.returncode != 0:
            return result.returncode, None, None, False
        expected = include_dir / f"{name}.h"
        header = expected
        if not expected.exists():
            generated = [
                path
                for path in include_dir.glob("*.h")
                if before.get(path) != path.stat().st_mtime_ns
            ]
            if len(generated) != 1:
                return 1, None, None, False
            header = generated[0]
        if not output.exists():
            return 1, None, None, False
        if not emit_llvm_text:
            artifact.mkdir(parents=True, exist_ok=True)
            shutil.copy2(output, artifact / "output")
            _sync_dsym(
                _dsym_path(output),
                artifact / _dsym_path(output).name,
            )
            dwo = output.with_suffix(".dwo")
            if dwo.exists():
                shutil.copy2(dwo, artifact / dwo.name)
            pdb = output.with_suffix(".pdb")
            if pdb.exists():
                shutil.copy2(pdb, artifact / pdb.name)
            if header.exists():
                shutil.copy2(header, artifact / header.name)
            if is_library_target:
                interface = output_dir / "cache" / f"{name}.plli"
                if interface.exists():
                    shutil.copy2(interface, artifact / f"{name}.plli")
        return 0, output, header, False

    package_message_id = _package_message_id(document, root)
    manifest_string = str(root / MANIFEST)

    def _build_target_message(
        target: Target,
        status: str,
        success: bool,
        output: Path | None,
        header: Path | None,
        cached: bool,
    ) -> dict:
        filenames = []
        if not check_mode:
            if output is not None:
                filenames.append(str(output))
            if header is not None:
                filenames.append(str(header))
        return {
            "reason": "target-finished",
            "package_id": package_message_id,
            "manifest_path": manifest_string,
            "target": _target_message(target),
            "success": success,
            "status": status,
            "fresh": cached,
            "filenames": filenames,
            "executable": (
                str(output)
                if output is not None and target.kind != "lib" and not check_mode
                else None
            ),
        }

    library_link_flags: list[str] = []

    def build_target(target: Target, group_flags: list[str]):
        target_group_flags = list(group_flags)
        if not target.lib_test:
            target_group_flags.extend(library_link_flags)
        task = progress.add(target.name)
        _emit_message(
            args,
            {
                "reason": "target-started",
                "package_id": package_message_id,
                "manifest_path": manifest_string,
                "target": _target_message(target),
            },
        )
        task.start()
        try:
            status, output, header, cached = _build_target(target, target_group_flags)
        except BaseException:
            task.finish("failed")
            _emit_message(
                args,
                _build_target_message(target, "failed", False, None, None, False),
            )
            raise
        if status != 0:
            task.finish("failed")
            message_status = "failed"
        elif cached:
            task.finish("cached")
            message_status = "cached"
        elif check_mode:
            task.finish("checked")
            message_status = "checked"
        else:
            task.finish("built")
            message_status = "built"
        _emit_message(
            args,
            _build_target_message(
                target,
                message_status,
                status == 0,
                output,
                header,
                cached,
            ),
        )
        return status, output, header

    built: dict[str, Path] = {}
    headers: dict[str, Path] = {}
    interfaces: dict[str, Path] = {}
    library_artifacts: dict[str, dict[str, str]] = {}
    library_output: Path | None = None
    package_api: Path | None = None
    if any(target.kind == "test" and target.harness for target in targets):
        harness_object = _build_test_harness(args, cache_dir, environment)
    for kind in TARGET_KINDS:
        group = [target for target in targets if target.kind == kind]
        if not group:
            continue
        group_flags = list(flags)
        if include_dev and kind in ("test", "bench", "example"):
            group_flags.extend(dev_flags)
            for object_path in dev_objects:
                group_flags.extend(["--link-object", object_path])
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
            if library_output is not None and not emit_llvm_text:
                library_link_flags = ["--link-object", str(library_output)]
            if kind in ("test", "bench", "example"):
                kind_prebuilt = cache_dir / f"prebuilt-{kind}s"
                if kind_prebuilt.is_dir():
                    group_flags[0:0] = [
                        "--module-root",
                        f"{package_name}={kind_prebuilt}",
                    ]
                    group_flags.extend(["-I", str(kind_prebuilt)])
            if not emit_llvm_text:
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
                if not check_mode and not emit_llvm_text:
                    artifacts = _build_library_artifacts(
                        target,
                        [str(output), *support_objects["lib"]],
                        group_flags,
                        output_dir,
                        platform,
                        progress,
                        ar=settings.ar,
                        environment=environment,
                    )
                    if artifacts is None:
                        return 1
                    if artifacts:
                        library_artifacts[key] = {
                            crate_type: str(path)
                            for crate_type, path in artifacts.items()
                        }
    if built and not check_mode:
        _write_build_metadata(
            output_dir,
            root,
            profile_config,
            {key: str(path) for key, path in built.items()},
            {key: str(path) for key, path in headers.items()},
            {key: str(path) for key, path in interfaces.items()},
            library_artifacts,
        )
    return 0
