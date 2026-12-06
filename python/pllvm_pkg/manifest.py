"""Manifest validation."""

from __future__ import annotations

from pathlib import Path

import tomlkit

from .dependencies import (
    DEPENDENCY_TABLES,
    dependency_source_signature,
    iter_dependency_declarations,
    validate_target_condition,
)
from .features import _feature_table
from .workspace import resolve_manifest_inheritance


def _dependency_label(table: str) -> str:
    if table == "dev-dependencies":
        return "dev dependency"
    if table == "build-dependencies":
        return "build dependency"
    return "dependency"


def _validate_dependency(
    name: str,
    spec,
    table: str,
    patches: dict,
    root: Path,
) -> None:
    label = _dependency_label(table)
    prefix = f"pllvm: {label} '{name}'"
    if isinstance(spec, str):
        if table == "build-dependencies":
            raise SystemExit(f"{prefix} must be a table")
        if name not in patches:
            raise SystemExit(
                f"{prefix} uses a version requirement, but no registry is "
                "available; use a git or path dependency or provide a [patch] entry"
            )
        return
    if not isinstance(spec, dict):
        raise SystemExit(f"{prefix} must be a table")
    if not spec:
        raise SystemExit(f"{prefix} is empty")
    if spec.get("workspace") is True:
        raise SystemExit(f"{prefix} has an unresolved workspace = true")
    if "version" in spec:
        raise SystemExit(
            f"{prefix} uses a version requirement, but no registry is available; "
            "use a git or path dependency"
        )
    if "git" not in spec and "path" not in spec:
        actual = str(spec.get("package", name))
        if name not in patches and actual not in patches:
            raise SystemExit(f"{prefix} must use a git or path source")
    if "path" in spec and "git" not in spec:
        if not str(spec.get("path", "")).strip():
            raise SystemExit(f"{prefix} has an empty path")
        if any(key in spec for key in ("rev", "tag", "branch")):
            raise SystemExit(f"path dependency '{name}' cannot pin a git revision")
    if "git" in spec:
        references = [key for key in ("rev", "tag", "branch") if key in spec]
        if len(references) > 1:
            raise SystemExit(f"{prefix} specifies multiple references")
        if not str(spec.get("git", "")).strip():
            raise SystemExit(f"{prefix} has an empty git URL")
    if "package" in spec and not str(spec["package"]).strip():
        raise SystemExit(f"{prefix} has an empty package name")
    if "optional" in spec and not isinstance(spec["optional"], bool):
        raise SystemExit(f"{prefix} optional must be a boolean")
    if table == "build-dependencies" and spec.get("optional") is True:
        raise SystemExit(f"pllvm: build dependency '{name}' cannot be optional")
    if "default-features" in spec and not isinstance(spec["default-features"], bool):
        raise SystemExit(f"{prefix} default-features must be a boolean")
    if "features" in spec and (
        not isinstance(spec["features"], list)
        or any(not isinstance(feature, str) for feature in spec["features"])
    ):
        raise SystemExit(f"{prefix} features must be a list")


def _validate_dependency_table(
    document: dict, table: str, patches: dict, root: Path
) -> None:
    dependencies = document.get(table, {})
    if not isinstance(dependencies, dict):
        raise SystemExit(f"pllvm: [{table}] must be a table")
    for name, spec in dependencies.items():
        _validate_dependency(str(name), spec, table, patches, root)


def _validate_target_tables(document, patches: dict, root: Path) -> None:
    targets = document.get("target")
    if targets is None:
        return
    if not isinstance(targets, dict):
        raise SystemExit("pllvm: [target] must be a table")
    for condition, group in targets.items():
        validate_target_condition(str(condition))
        if not isinstance(group, dict):
            raise SystemExit(f"pllvm: [target.'{condition}'] must be a table")
        for table in DEPENDENCY_TABLES.values():
            _validate_dependency_table(group, table, patches, root)


def _validate_dependency_conflicts(document, patches: dict, root: Path) -> None:
    sources: dict[str, tuple] = {}
    for declaration in iter_dependency_declarations(document):
        effective = declaration.spec
        actual = declaration.name
        if isinstance(effective, dict):
            actual = str(effective.get("package", declaration.name))
            patch = patches.get(declaration.name) or patches.get(actual)
            if patch is not None:
                effective = patch
        signature = dependency_source_signature(effective, root, actual)
        previous = sources.get(declaration.name)
        if previous is not None and previous != signature:
            raise SystemExit(
                f"pllvm: dependency '{declaration.name}' is declared with "
                "different sources"
            )
        sources[declaration.name] = signature


def validate_manifest(document: tomlkit.TOMLDocument, root: Path) -> None:
    resolve_manifest_inheritance(document, root)
    workspace = document.get("workspace")
    package = document.get("package")
    if not isinstance(package, dict):
        if not isinstance(workspace, dict):
            raise SystemExit("pllvm: manifest is missing [package]")
        package = None
    if package is not None:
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
                raise SystemExit(
                    "pllvm: [package].dialect must be an integer"
                ) from None
    else:
        name = root.name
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
    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        raise SystemExit("pllvm: [patch] must be a table")
    for name, spec in patches.items():
        if not isinstance(spec, dict) or not spec:
            raise SystemExit(f"pllvm: patch '{name}' must be a non-empty table")
        if "git" not in spec and "path" not in spec:
            raise SystemExit(f"pllvm: patch '{name}' must use a git or path source")
    for table in DEPENDENCY_TABLES.values():
        _validate_dependency_table(document, table, patches, root)
    _validate_target_tables(document, patches, root)
    if isinstance(workspace, dict):
        template = workspace.get("package")
        if template is not None and not isinstance(template, dict):
            raise SystemExit("pllvm: [workspace.package] must be a table")
        workspace_dependencies = workspace.get("dependencies")
        if workspace_dependencies is not None:
            if not isinstance(workspace_dependencies, dict):
                raise SystemExit("pllvm: [workspace.dependencies] must be a table")
            for name, spec in workspace_dependencies.items():
                if isinstance(spec, dict) and spec.get("workspace") is True:
                    raise SystemExit(
                        f"pllvm: [workspace.dependencies].{name} cannot set "
                        "workspace = true"
                    )
                _validate_dependency(str(name), spec, "dependencies", patches, root)
    _validate_dependency_conflicts(document, patches, root)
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
        deployment_target = build.get("deployment-target")
        if deployment_target is not None and (
            not isinstance(deployment_target, str) or not deployment_target.strip()
        ):
            raise SystemExit(
                "pllvm: [build].deployment-target must be a non-empty string"
            )
        for key in ("libs", "link-search", "link-args", "sources", "resources"):
            value = build.get(key, [])
            if isinstance(value, str):
                continue
            if not isinstance(value, list):
                raise SystemExit(f"pllvm: [build].{key} must be an array")
        rpaths = build.get("rpath", [])
        if isinstance(rpaths, str):
            rpaths = [rpaths]
        if not isinstance(rpaths, list):
            raise SystemExit("pllvm: [build].rpath must be an array")
        for entry in rpaths:
            if not isinstance(entry, str) or not entry:
                raise SystemExit(
                    "pllvm: [build].rpath entries must be non-empty strings"
                )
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
