"""Command-line package tool."""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

from .build import (
    BuildState,
    _build_environment,
    _build_package,
    _target_key,
    command_build,
)
from .build_scripts import (
    BuildContext,
    _build_script_cache_path,
    _default_build_inputs,
    _hash_file,
    _hash_path,
    apply_build_script_result,
    load_build_script_cache,
    resolve_build_python,
    run_build_script,
    save_build_script_cache,
)
from .commands import (
    _cargo_target_kind,
    _metadata_target,
    _package_id,
    _run_target_command,
    _vendor_manifest_path,
    _verify_vendor,
    command_add,
    command_bench,
    command_check,
    command_clean,
    command_fetch,
    command_fix,
    command_lock,
    command_metadata,
    command_new,
    command_remove,
    command_run,
    command_test,
    command_tree,
    command_ubi,
    command_update,
    command_vendor,
)
from .config import (
    Config,
    alias_config,
    expand_alias,
    load_config,
    reset_active_config,
    set_active_config,
)
from .dependencies import (
    DEPENDENCY_KINDS,
    DEPENDENCY_TABLES,
    _dependency_root,
    _dependency_search_roots,
    _effective_dependency,
    _hash_dependency_tree,
    _lock_packages,
    _run_git,
    _to_toml,
    _workspace_lock_document,
    active_dependency_declarations,
    active_dependency_map,
    artifact_cache_path,
    declared_dependency_map,
    dependency_flags,
    dependency_library_objects,
    dependency_source_signature,
    ensure_git_dependency,
    ensure_lock,
    fetch_dependency_graph,
    git_cache_path,
    git_revision,
    iter_dependency_declarations,
    load_lock_commits,
    load_lock_entries,
    parse_cfg_expression,
    prepare_dependency_api,
    target_condition_matches,
    validate_target_condition,
    write_lockfile,
)
from .export import (
    C_SOURCE_SUFFIXES,
    EXPORT_MARKER,
    ExportPackage,
    _collect_export_package,
    _export_c_object,
    _export_compiler_flags,
    _export_copy_build_inputs,
    _export_copy_data_files,
    _export_copy_link_search,
    _export_copy_local_path,
    _export_copy_pgo_profile,
    _export_dep_closure,
    _export_make_flags,
    _export_module_ir,
    _export_module_object,
    _export_package_order,
    _export_prepare_dir,
    _export_rewrite_source_filename,
    _export_target_module,
    _export_write_makefile,
    _export_write_readme,
    command_export,
)
from .features import (
    FeatureSelection,
    _feature_cfgs,
    _feature_table,
    _implicit_features,
    _optional_dependencies,
    _plan_feature_requests,
    _split_feature_list,
    dependency_feature_requests,
    plan_feature_graph,
    plan_workspace_features,
    resolve_features,
)
from .init import command_init
from .manifest import (
    validate_manifest,
)
from .profiles import (
    _merge_profile_tables,
    _profile_cfg_flags,
    resolve_profile,
)
from .remarks import (
    _add_remark_options,
    _append_remark_option,
    _normalize_remark_arguments,
    _remark_options,
    _RemarkFlagAction,
    _RemarkFormatAction,
    _RemarkGroupAction,
    _RemarkValueAction,
)
from .targets import (
    DEFAULT_TARGET_DIR,
    TARGET_KINDS,
    TARGET_TABLE,
    Target,
    _default_target_path,
    _discover_targets,
    _filter_required_features,
    _kind_enabled,
    _module_artifact_path,
    _module_codegen_flags,
    _module_codegen_settings,
    _module_name,
    _module_search_dirs,
    _support_sources,
    _target_entries,
    collect_targets,
    library_artifact_name,
    library_artifact_path,
    parse_crate_types,
    precompile_sources,
    prepare_package_api,
    select_targets,
    target_output_path,
    target_platform,
    workspace_selection,
)
from .workspace import (
    _HOST_TRIPLE,
    _PACKAGE_NAME_CACHE,
    _WORKSPACE_CACHE,
    LOCKFILE,
    MANIFEST,
    _hash_tree,
    _parse_toml,
    _remove_path,
    _workspace_patterns,
    compiler,
    find_manifest,
    find_workspace_root,
    host_executable,
    host_target_triple,
    load_lockfile,
    load_manifest,
    lock_root,
    package_is_workspace_member,
    package_name_for,
    package_output_dir,
    resolve_manifest,
    resolve_manifest_inheritance,
    save_manifest,
    vendor_root,
    workspace_default_members,
    workspace_members,
    workspace_root_for_package,
    workspace_table,
)

# Keep the historical `pllvm_pkg.cli` import surface working for tests and
# callers that imported helpers from this module. New code should import from
# the module that defines the helper.
__all__ = [
    "C_SOURCE_SUFFIXES",
    "DEFAULT_TARGET_DIR",
    "DEPENDENCY_KINDS",
    "DEPENDENCY_TABLES",
    "EXPORT_MARKER",
    "LOCKFILE",
    "MANIFEST",
    "TARGET_KINDS",
    "TARGET_TABLE",
    "_HOST_TRIPLE",
    "_PACKAGE_NAME_CACHE",
    "_WORKSPACE_CACHE",
    "BuildContext",
    "BuildState",
    "ExportPackage",
    "FeatureSelection",
    "Target",
    "_RemarkFlagAction",
    "_RemarkFormatAction",
    "_RemarkGroupAction",
    "_RemarkValueAction",
    "_add_remark_options",
    "_append_remark_option",
    "_build_environment",
    "_build_package",
    "_build_script_cache_path",
    "_cargo_target_kind",
    "_collect_export_package",
    "_default_build_inputs",
    "_default_target_path",
    "_dependency_root",
    "_dependency_search_roots",
    "_discover_targets",
    "_effective_dependency",
    "_export_c_object",
    "_export_compiler_flags",
    "_export_copy_build_inputs",
    "_export_copy_data_files",
    "_export_copy_link_search",
    "_export_copy_local_path",
    "_export_copy_pgo_profile",
    "_export_dep_closure",
    "_export_make_flags",
    "_export_module_ir",
    "_export_module_object",
    "_export_package_order",
    "_export_prepare_dir",
    "_export_rewrite_source_filename",
    "_export_target_module",
    "_export_write_makefile",
    "_export_write_readme",
    "_feature_cfgs",
    "_feature_table",
    "_filter_required_features",
    "_hash_dependency_tree",
    "_hash_file",
    "_hash_path",
    "_hash_tree",
    "_implicit_features",
    "_kind_enabled",
    "_lock_packages",
    "_merge_profile_tables",
    "_metadata_target",
    "_module_artifact_path",
    "_module_codegen_flags",
    "_module_codegen_settings",
    "_module_name",
    "_module_search_dirs",
    "_normalize_remark_arguments",
    "_optional_dependencies",
    "_package_id",
    "_parse_toml",
    "_plan_feature_requests",
    "_profile_cfg_flags",
    "_remark_options",
    "_remove_path",
    "_run_git",
    "_run_target_command",
    "_split_feature_list",
    "_support_sources",
    "_target_entries",
    "_target_key",
    "_to_toml",
    "_vendor_manifest_path",
    "_verify_vendor",
    "_workspace_lock_document",
    "_workspace_patterns",
    "active_dependency_declarations",
    "active_dependency_map",
    "apply_build_script_result",
    "artifact_cache_path",
    "build_parser",
    "collect_targets",
    "command_add",
    "command_bench",
    "command_build",
    "command_check",
    "command_clean",
    "command_export",
    "command_fetch",
    "command_lock",
    "command_metadata",
    "command_new",
    "command_remove",
    "command_run",
    "command_test",
    "command_tree",
    "command_ubi",
    "command_update",
    "command_vendor",
    "compiler",
    "declared_dependency_map",
    "dependency_feature_requests",
    "dependency_flags",
    "dependency_library_objects",
    "dependency_source_signature",
    "ensure_git_dependency",
    "ensure_lock",
    "fetch_dependency_graph",
    "find_manifest",
    "find_workspace_root",
    "git_cache_path",
    "git_revision",
    "host_executable",
    "host_target_triple",
    "iter_dependency_declarations",
    "library_artifact_name",
    "library_artifact_path",
    "load_build_script_cache",
    "load_lock_commits",
    "load_lock_entries",
    "load_lockfile",
    "load_manifest",
    "lock_root",
    "main",
    "package_is_workspace_member",
    "package_name_for",
    "package_output_dir",
    "parse_cfg_expression",
    "parse_crate_types",
    "plan_feature_graph",
    "plan_workspace_features",
    "precompile_sources",
    "prepare_dependency_api",
    "prepare_package_api",
    "resolve_build_python",
    "resolve_features",
    "resolve_manifest_inheritance",
    "resolve_profile",
    "run_build_script",
    "save_build_script_cache",
    "save_manifest",
    "select_targets",
    "target_condition_matches",
    "target_output_path",
    "target_platform",
    "validate_manifest",
    "validate_target_condition",
    "vendor_root",
    "workspace_default_members",
    "workspace_members",
    "workspace_root_for_package",
    "workspace_selection",
    "workspace_table",
    "write_lockfile",
]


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


def _add_workspace_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("-p", "--package", action="append", default=[])
    parser.add_argument("--workspace", "--all", dest="workspace", action="store_true")


def _add_global_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--manifest-path",
        help="path to pllvm.toml instead of searching from the working directory",
    )
    parser.add_argument(
        "--target-dir",
        help="directory for build artifacts (overrides [build] target-dir)",
    )
    parser.add_argument("--locked", action="store_true")
    parser.add_argument("--frozen", action="store_true")
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("-q", "--quiet", action="store_true")
    parser.add_argument("--color", choices=["auto", "always", "never"])
    parser.add_argument(
        "--error-format",
        choices=["human", "json"],
        help="compiler diagnostic format",
    )
    parser.add_argument(
        "--config",
        dest="config_overrides",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="override a configuration value",
    )
    parser.add_argument("-k", "--keep-going", action="store_true")
    parser.add_argument("-v", "--verbose", action="store_true")


def _add_message_format(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--message-format",
        choices=["human", "json"],
        default="human",
        help="diagnostic output format (default: human)",
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="pllvm")
    subcommands = parser.add_subparsers(dest="command", required=True)
    new = subcommands.add_parser("new", help="create a package")
    new.add_argument("path")
    new.add_argument("--name")
    new.add_argument("--lib", action="store_true", dest="new_lib")
    new.add_argument("--bin", action="store_true", dest="new_bin")
    new.add_argument(
        "--vcs",
        choices=["git", "none"],
        default="git",
        help="version control to initialize (default: git)",
    )
    _add_global_options(new)
    new.set_defaults(func=command_new, lib=False)
    init = subcommands.add_parser(
        "init", help="initialize a package in an existing directory"
    )
    init.add_argument("path", nargs="?", default=".")
    init.add_argument("--name")
    init.add_argument("--lib", action="store_true")
    init.add_argument("--bin", action="store_true")
    init.add_argument(
        "--vcs",
        choices=["git", "none"],
        default="git",
        help="version control to initialize (default: git)",
    )
    _add_global_options(init)
    init.set_defaults(func=command_init, lib=False, bin=False)
    build = subcommands.add_parser("build", help="build the current package")
    build.add_argument("--release", action="store_true")
    build.add_argument("--profile")
    build.add_argument("-j", "--jobs", type=int)
    build.add_argument("--target")
    build.add_argument("--python")
    build.add_argument(
        "--emit-llvm-text",
        action="store_true",
        help="write LLVM IR text for each selected target instead of linking",
    )
    _add_target_selection(build)
    _add_feature_options(build)
    _add_workspace_options(build)
    _add_remark_options(build)
    _add_global_options(build)
    _add_message_format(build)
    build.set_defaults(func=command_build, check=False)
    export = subcommands.add_parser(
        "export", help="export the package as LLVM IR and a Makefile"
    )
    export.add_argument("--release", action="store_true")
    export.add_argument("--profile")
    export.add_argument("-j", "--jobs", type=int)
    export.add_argument("--target")
    export.add_argument("--python")
    export.add_argument("-o", "--output")
    export.add_argument("--force", action="store_true")
    _add_feature_options(export)
    _add_workspace_options(export)
    _add_global_options(export)
    export.set_defaults(func=command_export)
    check = subcommands.add_parser("check", help="type-check the package")
    check.add_argument("file", nargs="?")
    check.add_argument("--release", action="store_true")
    check.add_argument("--profile")
    check.add_argument("-j", "--jobs", type=int)
    check.add_argument("--target")
    check.add_argument("--python")
    _add_target_selection(check)
    _add_feature_options(check)
    _add_workspace_options(check)
    _add_global_options(check)
    _add_message_format(check)
    check.set_defaults(func=command_check)
    run = subcommands.add_parser("run", help="build and run the package")
    run.add_argument("--release", action="store_true")
    run.add_argument("--profile")
    run.add_argument("-j", "--jobs", type=int)
    run.add_argument("--target")
    run.add_argument("--bin")
    run.add_argument("--example")
    run.add_argument("--python")
    _add_feature_options(run)
    _add_workspace_options(run)
    _add_remark_options(run)
    _add_global_options(run)
    _add_message_format(run)
    run.add_argument("args", nargs=argparse.REMAINDER)
    run.set_defaults(func=command_run)
    ubi = subcommands.add_parser(
        "ubi", help="run a package target with the UB-aware interpreter"
    )
    ubi.add_argument("--release", action="store_true")
    ubi.add_argument("--profile")
    ubi.add_argument("-j", "--jobs", type=int)
    ubi.add_argument("--target")
    ubi.add_argument("--bin")
    ubi.add_argument("--example")
    ubi.add_argument("--python")
    _add_feature_options(ubi)
    _add_workspace_options(ubi)
    _add_remark_options(ubi)
    _add_global_options(ubi)
    _add_message_format(ubi)
    ubi.add_argument("args", nargs=argparse.REMAINDER)
    ubi.set_defaults(func=command_ubi)
    test = subcommands.add_parser("test", help="build and run tests")
    test.add_argument("filter", nargs="?")
    test.add_argument("--release", action="store_true")
    test.add_argument("--profile")
    test.add_argument("-j", "--jobs", type=int)
    test.add_argument("--target")
    test.add_argument("--python")
    test.add_argument("--no-run", action="store_true")
    test.add_argument("--lib", action="store_true")
    test.add_argument("--tests", action="store_true")
    test.add_argument("--test", dest="test_name", metavar="NAME")
    test.add_argument("--all-targets", action="store_true")
    test.add_argument("--exact", action="store_true")
    test.add_argument("--skip", action="append", default=[])
    ignored = test.add_mutually_exclusive_group()
    ignored.add_argument("--ignored", action="store_true")
    ignored.add_argument("--include-ignored", action="store_true")
    test.add_argument("--list", dest="list_tests", action="store_true")
    test.add_argument("--test-threads", type=int)
    test.add_argument("--nocapture", action="store_true")
    test.add_argument("--show-output", action="store_true")
    test.add_argument(
        "--fail-fast", action=argparse.BooleanOptionalAction, default=False
    )
    test.add_argument("--shuffle", action="store_true")
    test.add_argument("--seed", type=int)
    test.add_argument("--format", choices=["pretty", "json"], default="pretty")
    _add_feature_options(test)
    _add_workspace_options(test)
    _add_remark_options(test)
    _add_global_options(test)
    _add_message_format(test)
    test.add_argument("args", nargs=argparse.REMAINDER)
    test.set_defaults(func=command_test)
    fix = subcommands.add_parser("fix", help="apply compiler fix-its")
    fix.add_argument("--release", action="store_true")
    fix.add_argument("--profile")
    fix.add_argument("--target")
    fix.add_argument("--lib", action="store_true")
    fix.add_argument("--bins", action="store_true")
    fix.add_argument("--tests", action="store_true")
    fix.add_argument("--benches", action="store_true")
    fix.add_argument("--examples", action="store_true")
    fix.add_argument("--all-targets", action="store_true")
    fix.add_argument("--allow-dirty", action="store_true")
    fix.add_argument("--allow-staged", action="store_true")
    fix.add_argument("--allow-no-vcs", action="store_true")
    fix.add_argument("--broken-code", action="store_true")
    _add_feature_options(fix)
    _add_workspace_options(fix)
    _add_global_options(fix)
    fix.set_defaults(func=command_fix)
    bench = subcommands.add_parser("bench", help="build and run benchmarks")
    bench.add_argument("name", nargs="?")
    bench.add_argument("--release", action="store_true")
    bench.add_argument("--profile")
    bench.add_argument("-j", "--jobs", type=int)
    bench.add_argument("--target")
    bench.add_argument("--python")
    bench.add_argument("--no-run", action="store_true")
    _add_feature_options(bench)
    _add_workspace_options(bench)
    _add_remark_options(bench)
    _add_global_options(bench)
    _add_message_format(bench)
    bench.add_argument("args", nargs=argparse.REMAINDER)
    bench.set_defaults(func=command_bench)
    metadata = subcommands.add_parser("metadata", help="print package metadata as JSON")
    metadata.add_argument("--no-deps", action="store_true")
    metadata.add_argument("--format-version", type=int, default=1)
    _add_feature_options(metadata)
    _add_workspace_options(metadata)
    _add_global_options(metadata)
    metadata.set_defaults(func=command_metadata)
    add = subcommands.add_parser("add", help="add a git dependency pinned to a tag")
    add.add_argument("name")
    add.add_argument("--git", required=True)
    add.add_argument("--tag", required=True)
    add.add_argument("--optional", action="store_true")
    add_kind = add.add_mutually_exclusive_group()
    add_kind.add_argument("--dev", action="store_true")
    add_kind.add_argument("--build", action="store_true")
    add.add_argument(
        "--target",
        help="target triple or cfg expression for a target-specific dependency",
    )
    _add_global_options(add)
    add.set_defaults(func=command_add)
    remove = subcommands.add_parser("remove", help="remove a dependency")
    remove.add_argument("name")
    remove_kind = remove.add_mutually_exclusive_group()
    remove_kind.add_argument("--dev", action="store_true")
    remove_kind.add_argument("--build", action="store_true")
    remove.add_argument(
        "--target",
        help="target triple or cfg expression for a target-specific dependency",
    )
    _add_global_options(remove)
    remove.set_defaults(func=command_remove)
    tree = subcommands.add_parser("tree", help="print the dependency tree")
    _add_global_options(tree)
    tree.set_defaults(func=command_tree)
    clean = subcommands.add_parser("clean", help="remove build artifacts")
    _add_global_options(clean)
    clean.set_defaults(func=command_clean)
    vendor = subcommands.add_parser("vendor", help="vendor dependencies")
    vendor.add_argument("--check", action="store_true")
    _add_global_options(vendor)
    vendor.set_defaults(func=command_vendor)
    fetch = subcommands.add_parser("fetch", help="fetch dependencies")
    _add_global_options(fetch)
    fetch.set_defaults(func=command_fetch)
    update = subcommands.add_parser("update", help="update the lockfile")
    update.add_argument("name", nargs="?")
    _add_global_options(update)
    update.set_defaults(func=command_update)
    return parser


def _split_passthrough(argv: list[str]) -> tuple[list[str], list[str]]:
    """Split package arguments from arguments destined for the built binary."""
    if "--" not in argv:
        return argv, []
    index = argv.index("--")
    return argv[:index], argv[index + 1 :]


def _apply_config(args: argparse.Namespace, config: Config) -> None:
    """Apply configuration to parsed arguments and install it as active."""
    if getattr(args, "target", None) is None and config.target:
        args.target = config.target
    if getattr(args, "jobs", None) is None and config.jobs is not None:
        args.jobs = config.jobs
    if getattr(args, "target_dir", None):
        config.target_dir = Path(args.target_dir).expanduser().resolve()
    if getattr(args, "frozen", False):
        args.locked = True
        args.offline = True
    if config.offline:
        args.offline = True
    if getattr(args, "quiet", False):
        args.verbose = False
    elif not getattr(args, "verbose", False) and config.verbose:
        args.verbose = True
    if config.quiet:
        args.quiet = True
        args.verbose = False
    if getattr(args, "color", None) is None:
        args.color = config.color
    args.config = config


def _check_locked(args: argparse.Namespace) -> None:
    """Reject builds that would create or update the lockfile under --locked."""
    if not getattr(args, "locked", False):
        return
    if getattr(args, "command", None) not in (
        "build",
        "check",
        "run",
        "test",
        "bench",
        "ubi",
        "export",
        "metadata",
        "fetch",
        "vendor",
    ):
        return
    manifest = resolve_manifest(args)
    root = manifest.parent.resolve()
    workspace = workspace_root_for_package(root)
    if workspace is not None:
        document = _workspace_lock_document(workspace)
        lock_dir = workspace
    else:
        document = load_manifest(manifest)
        lock_dir = root
    lock = lock_dir / LOCKFILE
    if not lock.exists():
        raise SystemExit(
            f"pllvm: --locked requires {LOCKFILE}; run 'pllvm update' to create it"
        )
    ensure_lock(lock_dir, document, bool(getattr(args, "offline", False)))


def _dispatch(args: argparse.Namespace) -> int:
    # command_export predates --manifest-path and resolves the package from the
    # working directory. Run it from the manifest directory so the global
    # option works there too.
    if args.command == "export" and getattr(args, "manifest_path", None):
        manifest = resolve_manifest(args)
        previous = Path.cwd()
        os.chdir(manifest.parent)
        try:
            return args.func(args)
        finally:
            os.chdir(previous)
    return args.func(args)


def main(argv: list[str] | None = None) -> int:
    if argv is None:
        argv = sys.argv[1:]
    head, passthrough = _split_passthrough(list(argv))
    if head and not head[0].startswith("-"):
        head = expand_alias(head, alias_config(head))
    parser = build_parser()
    args = parser.parse_args(_normalize_remark_arguments(head))
    if passthrough:
        if args.command not in ("run", "test", "bench", "ubi"):
            parser.error("unexpected arguments after '--'")
        args.args = passthrough
    config = load_config(
        Path.cwd(), list(getattr(args, "config_overrides", []) or []), os.environ
    )
    _apply_config(args, config)
    set_active_config(config)
    try:
        _check_locked(args)
        return _dispatch(args)
    finally:
        reset_active_config()
