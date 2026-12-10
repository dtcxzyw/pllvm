"""Package command implementations."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import tomlkit
from tomlkit.items import KeyType, SingleKey

from . import test_runner
from .build import BuildState, command_build
from .config import apply_environment, target_settings
from .dependencies import (
    DEPENDENCY_TABLES,
    _dependency_root,
    _effective_dependency,
    _workspace_lock_document,
    ensure_git_dependency,
    fetch_dependency_graph,
    iter_dependency_declarations,
    load_lock_commits,
    load_lock_entries,
    validate_target_condition,
    write_lockfile,
)
from .features import _feature_table, resolve_features
from .fix import FixApplyError, FixCommandError
from .fix import fix as apply_fix
from .manifest import validate_manifest
from .profiles import resolve_profile
from .remarks import _remark_options
from .targets import (
    Target,
    collect_targets,
    select_targets,
    target_output_path,
    workspace_selection,
)
from .workspace import (
    _PACKAGE_NAME_CACHE,
    _WORKSPACE_CACHE,
    LOCKFILE,
    MANIFEST,
    _remove_path,
    compiler,
    find_manifest,
    find_workspace_root,
    host_executable,
    load_manifest,
    load_manifest_raw,
    lock_root,
    package_output_dir,
    package_start,
    resolve_manifest,
    save_manifest,
    target_directory,
    vendor_root,
    workspace_default_members,
    workspace_members,
    workspace_root_for_package,
)


def _find_git_root(start: Path) -> Path | None:
    for directory in (start, *start.parents):
        if (directory / ".git").exists():
            return directory
    return None


def _global_options(args: argparse.Namespace) -> dict:
    """Copy configuration options into a nested command namespace."""
    names = (
        "manifest_path",
        "target_dir",
        "locked",
        "frozen",
        "quiet",
        "color",
        "error_format",
        "config",
        "keep_going",
    )
    return {name: getattr(args, name, None) for name in names}


def _json_messages(args: argparse.Namespace) -> bool:
    return getattr(args, "message_format", "human") == "json"


def _run_command_for(
    args: argparse.Namespace, binary: Path, run_args: list[str]
) -> list[str]:
    settings = target_settings(getattr(args, "config", None), args.target)
    return [*settings.runner, str(binary), *run_args]


def _run_environment(args: argparse.Namespace) -> dict[str, str]:
    environment = os.environ.copy()
    return apply_environment(environment, getattr(args, "config", None))


def _initialize_git(root: Path) -> None:
    result = subprocess.run(
        ["git", "init", "--quiet"],
        cwd=root,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        suffix = f": {detail}" if detail else ""
        raise SystemExit(f"pllvm: git init failed{suffix}")
    gitignore = root / ".gitignore"
    if not gitignore.exists():
        gitignore.write_text("/build/\n")


def command_new(args: argparse.Namespace) -> int:
    if getattr(args, "new_lib", False) and getattr(args, "new_bin", False):
        raise SystemExit("pllvm: choose --lib or --bin, not both")
    vcs = getattr(args, "vcs", "git")
    if vcs not in ("git", "none"):
        raise SystemExit(f"pllvm: unsupported version control '{vcs}'")
    root = Path(args.path)
    if root.exists() and not root.is_dir():
        raise SystemExit(f"pllvm: '{root}' already exists and is not a directory")
    if root.is_dir() and any(root.iterdir()):
        raise SystemExit(f"pllvm: '{root}' already exists and is not empty")
    resolved_root = root.resolve()
    workspace = find_workspace_root(root.parent.resolve())
    project_root = (
        workspace
        if workspace is not None and workspace != resolved_root
        else resolved_root
    )
    if (
        vcs == "git"
        and _find_git_root(project_root) is None
        and shutil.which("git") is None
    ):
        raise SystemExit("pllvm: git is required for --vcs git")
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
    if workspace is not None and workspace != root.resolve():
        workspace_manifest = workspace / MANIFEST
        workspace_document = load_manifest_raw(workspace_manifest)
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
    if vcs == "git" and _find_git_root(project_root) is None:
        _initialize_git(project_root)
    _WORKSPACE_CACHE.clear()
    _PACKAGE_NAME_CACHE.clear()
    print(f"created {root} ({'library' if is_lib else 'binary'} '{name}')")
    return 0


def command_run(args: argparse.Namespace) -> int:
    workspace, members = workspace_selection(package_start(args), args)
    if workspace is not None:
        if len(members) != 1:
            raise SystemExit("pllvm: select one package with -p to run a binary")
        root = members[0]
        manifest_path = root / MANIFEST
    else:
        manifest_path = resolve_manifest(args)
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
        verbose=getattr(args, "verbose", False),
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
        message_format=getattr(args, "message_format", "human"),
        emit_build_finished=True,
        **_global_options(args),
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
    environment = _run_environment(args)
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
    return subprocess.run(
        _run_command_for(args, binary, run_args), env=environment
    ).returncode


def _run_target_command(args: argparse.Namespace, kind: str) -> int:
    workspace, members = workspace_selection(package_start(args), args)
    if workspace is None:
        members = [resolve_manifest(args).parent]
    default_profile = "bench" if kind == "bench" and not args.release else None
    build_args = argparse.Namespace(
        command="build",
        release=args.release,
        profile=args.profile or default_profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        verbose=getattr(args, "verbose", False),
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
        message_format=getattr(args, "message_format", "human"),
        emit_build_finished=True,
        **_global_options(args),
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
    environment = _run_environment(args)
    any_target = False
    failure = 0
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
            command = _run_command_for(args, binary, run_args)
            if not getattr(args, "quiet", False):
                stream = sys.stderr if _json_messages(args) else sys.stdout
                print(f"running {target.name}", file=stream, flush=True)
            if getattr(args, "verbose", False):
                print(f"  binary: {binary}")
                print(f"  command: {' '.join(command)}")
            result = subprocess.run(command, env=environment)
            if result.returncode != 0:
                if getattr(args, "verbose", False):
                    print(
                        f"{kind} '{target.name}' exited with "
                        f"status {result.returncode}",
                        flush=True,
                    )
                if failure == 0:
                    failure = result.returncode
    if name and not any_target:
        raise SystemExit(f"pllvm: no {kind} target named '{name}'")
    return failure


def command_test(args: argparse.Namespace) -> int:
    workspace, members = workspace_selection(package_start(args), args)
    if workspace is None:
        members = [resolve_manifest(args).parent]
    build_args = argparse.Namespace(
        command="test",
        release=args.release,
        profile=args.profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        verbose=getattr(args, "verbose", False),
        bin=None,
        bins=False,
        lib=bool(getattr(args, "lib", False)),
        tests=bool(getattr(args, "tests", False)),
        benches=False,
        examples=False,
        example=None,
        all_targets=bool(getattr(args, "all_targets", False)),
        check=False,
        features=args.features,
        all_features=args.all_features,
        no_default_features=args.no_default_features,
        test_name=getattr(args, "test_name", None),
        bench_name=None,
        build_state=BuildState(),
        package=getattr(args, "package", []),
        workspace=getattr(args, "workspace", False),
        single_package=False,
        remark_options=_remark_options(args),
        message_format=getattr(args, "message_format", "human"),
        emit_build_finished=True,
        **_global_options(args),
    )
    if command_build(build_args) != 0:
        return 1
    if getattr(args, "no_run", False):
        return 0

    profile = args.profile or ("release" if args.release else "dev")
    run_args = list(getattr(args, "args", []))
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    filters = [args.filter] if getattr(args, "filter", None) else []
    skip = list(getattr(args, "skip", None) or [])
    list_tests = bool(getattr(args, "list_tests", False))
    format_name = getattr(args, "format", "pretty")
    environment = _run_environment(args)
    test_prefix = target_settings(getattr(args, "config", None), args.target).runner
    failure = 0
    any_target = False

    for package_root in members or []:
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            continue
        document = load_manifest(manifest_path)
        selected = [
            target
            for target in select_targets(args, document, package_root)
            if target.kind == "test"
        ]
        multiple = len(selected) > 1
        for target in selected:
            binary = target_output_path(
                package_output_dir(package_root, profile, args.target), target
            )
            if not binary.exists():
                continue
            any_target = True
            if target.harness:
                try:
                    specs = test_runner.discover(
                        str(binary),
                        command_prefix=test_prefix,
                        env=environment,
                    )
                    specs = test_runner.select(
                        specs,
                        filters=filters,
                        exact=bool(getattr(args, "exact", False)),
                        skip_patterns=skip,
                        ignored=bool(getattr(args, "ignored", False)),
                        include_ignored=bool(getattr(args, "include_ignored", False)),
                    )
                    if list_tests:
                        for spec in specs:
                            label = spec.name
                            if spec.ignored:
                                label += " [ignored]"
                            if multiple:
                                label = f"{target.name}: {label}"
                            print(label)
                        continue
                    summary = test_runner.run(
                        str(binary),
                        specs,
                        jobs=getattr(args, "test_threads", None),
                        nocapture=bool(getattr(args, "nocapture", False)),
                        show_output=bool(getattr(args, "show_output", False)),
                        fail_fast=bool(getattr(args, "fail_fast", False)),
                        shuffle=bool(getattr(args, "shuffle", False)),
                        seed=getattr(args, "seed", None),
                        format=format_name,
                        extra_args=run_args,
                        command_prefix=test_prefix,
                        env=environment,
                    )
                except (ValueError, test_runner.TestRunnerError) as error:
                    raise SystemExit(f"pllvm: {error}") from None
                if summary.exit_code != 0 and failure == 0:
                    failure = summary.exit_code or 1
                if summary.exit_code != 0 and getattr(args, "fail_fast", False):
                    return failure
                continue

            command = _run_command_for(
                args, binary, [*run_args, "--list"] if list_tests else run_args
            )
            if not getattr(args, "quiet", False):
                stream = sys.stderr if _json_messages(args) else sys.stdout
                print(f"running {target.name}", file=stream, flush=True)
            if getattr(args, "verbose", False):
                print(f"  binary: {binary}")
                print(f"  command: {' '.join(command)}")
            result = subprocess.run(command, env=environment)
            if result.returncode != 0 and failure == 0:
                failure = result.returncode
            if result.returncode != 0 and getattr(args, "fail_fast", False):
                return failure
    if not any_target:
        return 0
    return failure


def command_bench(args: argparse.Namespace) -> int:
    return _run_target_command(args, "bench")


def _fix_check_command(args: argparse.Namespace) -> list[str]:
    command = [
        compiler(),
        "check",
        "--message-format=json",
        "--error-format=json",
    ]
    if getattr(args, "manifest_path", None):
        command.extend(["--manifest-path", str(args.manifest_path)])
    if getattr(args, "target", None):
        command.extend(["--target", str(args.target)])
    if getattr(args, "release", False):
        command.append("--release")
    if getattr(args, "profile", None):
        command.extend(["--profile", str(args.profile)])
    if getattr(args, "features", None):
        command.extend(["--features", str(args.features)])
    if getattr(args, "all_features", False):
        command.append("--all-features")
    if getattr(args, "no_default_features", False):
        command.append("--no-default-features")
    if getattr(args, "workspace", False) or getattr(args, "all", False):
        command.append("--workspace")
    for name in getattr(args, "package", None) or []:
        command.extend(["-p", str(name)])
    if getattr(args, "all_targets", False):
        command.append("--all-targets")
    else:
        for name, option in (
            ("lib", "--lib"),
            ("bins", "--bins"),
            ("tests", "--tests"),
            ("benches", "--benches"),
            ("examples", "--examples"),
        ):
            if getattr(args, name, False):
                command.append(option)
    if getattr(args, "offline", False):
        command.append("--offline")
    if getattr(args, "locked", False):
        command.append("--locked")
    if getattr(args, "frozen", False):
        command.append("--frozen")
    if getattr(args, "target_dir", None):
        command.extend(["--target-dir", str(args.target_dir)])
    if getattr(args, "quiet", False):
        command.append("--quiet")
    if getattr(args, "color", None):
        command.extend(["--color", str(args.color)])
    if getattr(args, "keep_going", False):
        command.append("--keep-going")
    for override in getattr(args, "config_overrides", None) or []:
        command.extend(["--config", str(override)])
    return command


def _check_fix_vcs(args: argparse.Namespace, root: Path) -> None:
    if shutil.which("git") is None:
        if getattr(args, "allow_no_vcs", False):
            return
        raise SystemExit("pllvm: fix requires git; pass --allow-no-vcs to skip")
    result = subprocess.run(
        ["git", "-C", str(root), "status", "--porcelain"],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        if getattr(args, "allow_no_vcs", False):
            return
        raise SystemExit(
            "pllvm: fix requires a git repository; pass --allow-no-vcs to skip"
        )
    staged = False
    dirty = False
    for line in result.stdout.splitlines():
        if len(line) < 2:
            continue
        index = line[0]
        worktree = line[1]
        if line.startswith("??"):
            dirty = True
        elif index not in (" ", "?"):
            staged = True
        if worktree not in (" ", "?"):
            dirty = True
    if staged and not getattr(args, "allow_staged", False):
        raise SystemExit(
            "pllvm: fix found staged changes; pass --allow-staged to proceed"
        )
    if dirty and not getattr(args, "allow_dirty", False):
        raise SystemExit(
            "pllvm: fix found uncommitted changes; pass --allow-dirty to proceed"
        )


def command_fix(args: argparse.Namespace) -> int:
    root = package_start(args)
    _check_fix_vcs(args, root)
    command = _fix_check_command(args)
    try:
        summary = apply_fix(command, root, max_iterations=10)
    except (FixApplyError, FixCommandError) as error:
        raise SystemExit(f"pllvm: {error}") from None
    for path in summary.changed_files:
        print(f"fixed {path}")
    if summary.applied_fixes:
        print(
            f"applied {summary.applied_fixes} fix(es) in "
            f"{summary.iterations} iteration(s)"
        )
    else:
        print("no fixes needed")
    remaining = [
        diagnostic
        for diagnostic in summary.remaining_diagnostics
        if diagnostic.severity in ("error", "fatal")
    ]
    return 1 if remaining else 0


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
        verbose=getattr(args, "verbose", False),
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
        message_format=getattr(args, "message_format", "human"),
        emit_build_finished=True,
        **_global_options(args),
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
        "crate_types": (list(target.crate_types) if target.is_library else ["bin"]),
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
    manifest_path = resolve_manifest(args)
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
        patches = package_document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        for declaration in iter_dependency_declarations(package_document):
            effective, _ = _effective_dependency(
                declaration.name, declaration.spec, patches
            )
            if not isinstance(effective, dict):
                continue
            dependency_root = _dependency_root(
                package_root,
                declaration.name,
                effective,
                bool(getattr(args, "offline", False)),
            ).resolve()
            dep_manifest = dependency_root / MANIFEST
            if not dep_manifest.exists():
                continue
            queue.append(dependency_root)

    dependency_entries: dict[str, list[dict]] = {key: [] for key in ids.values()}
    nodes: dict[str, dict] = {}
    node_dependencies: dict[str, dict[tuple[str, str], dict]] = {
        key: {} for key in ids.values()
    }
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
            target=getattr(args, "target", None),
            include_dev=True,
        )
        nodes[package_id] = {
            "id": package_id,
            "dependencies": [],
            "deps": [],
            "features": sorted(selection.active),
        }
        if getattr(args, "no_deps", False):
            continue
        patches = package_document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        for declaration in iter_dependency_declarations(package_document):
            effective, actual = _effective_dependency(
                declaration.name, declaration.spec, patches
            )
            if not isinstance(effective, dict):
                continue
            dependency_root = _dependency_root(
                package_root,
                declaration.name,
                effective,
                bool(getattr(args, "offline", False)),
            ).resolve()
            dependency_id = ids.get(dependency_root)
            if dependency_id is None:
                continue
            kind = None if declaration.kind == "normal" else declaration.kind
            dependency_entries[package_id].append(
                {
                    "name": actual,
                    "source": None,
                    "req": "*",
                    "kind": kind,
                    "kind_name": declaration.kind,
                    "rename": None if actual == declaration.name else declaration.name,
                    "optional": bool(effective.get("optional", False)),
                    "uses_default_features": bool(
                        effective.get("default-features", True)
                    ),
                    "features": list(effective.get("features", [])),
                    "target": declaration.target,
                    "registry": None,
                }
            )
            if dependency_id not in nodes[package_id]["dependencies"]:
                nodes[package_id]["dependencies"].append(dependency_id)
            key = (declaration.name, dependency_id)
            entry = node_dependencies[package_id].get(key)
            if entry is None:
                entry = {
                    "name": declaration.name,
                    "pkg": dependency_id,
                    "dep_kinds": [],
                }
                node_dependencies[package_id][key] = entry
            dep_kind = {"kind": kind, "target": declaration.target}
            if dep_kind not in entry["dep_kinds"]:
                entry["dep_kinds"].append(dep_kind)
    for package in packages:
        package["dependencies"] = dependency_entries.get(package["id"], [])
    for package_id, entries in node_dependencies.items():
        nodes[package_id]["deps"] = list(entries.values())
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
        "target_directory": str(target_directory(workspace_root)),
        "version": 1,
        "workspace_root": str(workspace_root),
        "metadata": None,
    }
    print(json.dumps(output, indent=2))
    return 0


def _dependency_table(document, table: str, target: str | None):
    if target is None:
        return document.get(table)
    targets = document.get("target")
    if not isinstance(targets, dict):
        return None
    group = targets.get(target)
    if not isinstance(group, dict):
        return None
    return group.get(table)


def _dependency_location(document, name: str, target: str | None = None):
    locations = []
    for kind in ("normal", "dev", "build"):
        table = DEPENDENCY_TABLES[kind]
        if target is None:
            targets = document.get("target")
            conditions = [None]
            if isinstance(targets, dict):
                conditions.extend(str(key) for key in targets)
        else:
            conditions = [target]
        for condition in conditions:
            entries = _dependency_table(document, table, condition)
            if isinstance(entries, dict) and name in entries:
                locations.append((condition, kind))
    return locations


def _remove_dependency_table(document, table: str, target: str | None) -> None:
    if target is None:
        if table in document:
            del document[table]
        return
    targets = document.get("target")
    if not isinstance(targets, dict):
        return
    group = targets.get(target)
    if not isinstance(group, dict):
        return
    if table in group:
        del group[table]
    if not group:
        del targets[target]


def command_add(args: argparse.Namespace) -> int:
    manifest_path = resolve_manifest(args)
    document = load_manifest_raw(manifest_path)
    kind = "dev" if getattr(args, "dev", False) else "normal"
    if getattr(args, "build", False):
        kind = "build"
    table_name = DEPENDENCY_TABLES[kind]
    target = getattr(args, "target", None)
    container = document
    if target is not None:
        targets = document.get("target")
        if not isinstance(targets, dict):
            targets = tomlkit.table()
            document["target"] = targets
        group = targets.get(target)
        if not isinstance(group, dict):
            group = tomlkit.table()
            key = (
                SingleKey(str(target), KeyType.Literal)
                if "'" not in str(target)
                else str(target)
            )
            targets[key] = group
        container = group
    dependencies = container.get(table_name)
    if not isinstance(dependencies, dict):
        dependencies = tomlkit.table()
        container[table_name] = dependencies
    table = tomlkit.inline_table()
    table["git"] = args.git
    table["tag"] = args.tag
    if getattr(args, "optional", False):
        table["optional"] = True
    dependencies[args.name] = table
    # Validate a resolved copy so inheritance syntax in the saved manifest is
    # preserved.
    validate_manifest(tomlkit.parse(tomlkit.dumps(document)), manifest_path.parent)
    save_manifest(manifest_path, document)
    print(f"added dependency '{args.name}'")
    return 0


def command_remove(args: argparse.Namespace) -> int:
    manifest_path = resolve_manifest(args)
    document = load_manifest_raw(manifest_path)
    target = getattr(args, "target", None)
    if target is not None:
        validate_target_condition(target)
    kinds = ["normal", "dev", "build"]
    if getattr(args, "dev", False):
        kinds = ["dev"]
    elif getattr(args, "build", False):
        kinds = ["build"]
    locations = [
        location
        for location in _dependency_location(document, args.name, target)
        if location[1] in kinds
    ]
    if not locations:
        raise SystemExit(f"pllvm: dependency '{args.name}' not found")
    if len(locations) > 1:
        raise SystemExit(
            f"pllvm: dependency '{args.name}' is ambiguous; select one table "
            "with --dev, --build, or --target"
        )
    condition, kind = locations[0]
    table_name = DEPENDENCY_TABLES[kind]
    entries = _dependency_table(document, table_name, condition)
    del entries[args.name]
    if not entries:
        _remove_dependency_table(document, table_name, condition)
    save_manifest(manifest_path, document)
    print(f"removed dependency '{args.name}'")
    return 0


def command_tree(args: argparse.Namespace) -> int:
    manifest_path = resolve_manifest(args)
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

    def visit(
        package_root: Path,
        package_document,
        depth: int,
        edge_label: str | None = None,
    ) -> None:
        package = package_document.get("package", {})
        name = str(package.get("name", package_root.name))
        print(edge_label or f"{'  ' * depth}{name} {package_root}")
        if package_root in visited:
            return
        visited.add(package_root)
        patches = package_document.get("patch", {})
        if not isinstance(patches, dict):
            patches = {}
        for declaration in iter_dependency_declarations(package_document):
            effective, actual = _effective_dependency(
                declaration.name, declaration.spec, patches
            )
            annotations = [declaration.kind]
            if declaration.target is not None:
                annotations.append(declaration.target)
            if actual != declaration.name:
                annotations.append(f"as {actual}")
            suffix = f" [{', '.join(annotations)}]" if annotations else ""
            label = f"{'  ' * (depth + 1)}{declaration.name}{suffix}"
            if not isinstance(effective, dict):
                print(f"{label} {effective}")
                continue
            if "path" in effective:
                dependency_root = (package_root / str(effective["path"])).resolve()
            elif "git" in effective:
                dependency_root = (
                    vendor_root(package_root) / "vendor" / declaration.name
                )
                if effective.get("path"):
                    dependency_root = dependency_root / str(effective["path"])
            else:
                print(f"{label} {effective}")
                continue
            dependency_manifest = dependency_root / MANIFEST
            if dependency_manifest.exists():
                visit(
                    dependency_root,
                    load_manifest(dependency_manifest),
                    depth + 1,
                    f"{label} {dependency_root}",
                )
            else:
                print(f"{label} {dependency_root}")

    if workspace is not None:
        print(f"workspace {root}")
        for member in roots:
            visit(member, load_manifest(member / MANIFEST), 1)
    else:
        visit(root, load_manifest(manifest_path), 0)
    return 0


def command_clean(args: argparse.Namespace) -> int:
    manifest_path = resolve_manifest(args)
    build = target_directory(lock_root(manifest_path.parent))
    if build.exists() or build.is_symlink():
        _remove_path(build)
    print("removed build directory")
    return 0


def _vendor_manifest_path(root: Path) -> Path:
    return vendor_root(root) / "vendor" / ".pllvm-vendor.toml"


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
    manifest_path = resolve_manifest(args)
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
    vendor = vendor_root(root) / "vendor"
    vendor.mkdir(exist_ok=True)
    entries = []
    seen: set[str] = set()
    for declaration in iter_dependency_declarations(document):
        name = declaration.name
        spec = declaration.spec
        if name in seen:
            continue
        seen.add(name)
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
    manifest_path = resolve_manifest(args)
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    write_lockfile(
        root, document, bool(getattr(args, "offline", False)), refresh, update_name
    )
    print(f"wrote {LOCKFILE}")
    return 0


def command_fetch(args: argparse.Namespace) -> int:
    manifest_path = resolve_manifest(args)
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


def command_ubi(args: argparse.Namespace) -> int:
    """Compile a package target to LLVM IR and interpret the linked module."""
    workspace, members = workspace_selection(package_start(args), args)
    if workspace is not None:
        if len(members) != 1:
            raise SystemExit("pllvm: select one package with -p to run ubi")
        root = members[0]
        manifest_path = root / MANIFEST
    else:
        manifest_path = resolve_manifest(args)
        root = manifest_path.parent
    document = load_manifest(manifest_path)

    if args.example:
        target_name = args.example
        target_bin = None
    else:
        bins = [
            target.name for target in collect_targets(document, root, kinds=("bin",))
        ]
        default_run = document.get("package", {}).get("default-run")
        package_name = str(document.get("package", {}).get("name", root.name))
        if args.bin:
            target_name = args.bin
        elif default_run:
            target_name = str(default_run)
        elif bins:
            target_name = package_name if package_name in bins else bins[0]
        else:
            raise SystemExit("pllvm: no binary target to run with ubi")
        target_bin = target_name

    build_args = argparse.Namespace(
        command="ubi",
        release=args.release,
        profile=args.profile,
        target=args.target,
        offline=args.offline,
        python=getattr(args, "python", None),
        jobs=getattr(args, "jobs", None),
        verbose=getattr(args, "verbose", False),
        bin=target_bin,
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
        message_format=getattr(args, "message_format", "human"),
        emit_build_finished=True,
        ubi=True,
        emit_llvm_text=True,
        **_global_options(args),
    )
    if command_build(build_args) != 0:
        return 1

    profile = args.profile or ("release" if args.release else "dev")
    output_dir = package_output_dir(root, profile, args.target)
    llvm_files: set[str] = set()
    build_json = output_dir / "build.json"
    if build_json.exists():
        try:
            metadata = json.loads(build_json.read_text())
        except (OSError, ValueError):
            metadata = {}
        targets = metadata.get("targets", {}) if isinstance(metadata, dict) else {}
        if isinstance(targets, dict):
            llvm_files.update(str(path) for path in targets.values())
    for directory in sorted((output_dir / "cache").glob("prebuilt*")):
        if directory.is_dir():
            llvm_files.update(str(path) for path in directory.rglob("*.ll"))
    llvm_files = sorted(path for path in llvm_files if Path(path).exists())
    if not llvm_files:
        raise SystemExit("pllvm: ubi did not produce any LLVM IR modules")

    run_args = list(args.args)
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    command = [
        compiler(),
        "--ubi",
        "--ubi-argv0",
        target_name,
        *llvm_files,
        "--",
        *run_args,
    ]
    if getattr(args, "verbose", False):
        print(f"  command: {' '.join(command)}")
    return subprocess.run(command, env=_run_environment(args)).returncode
