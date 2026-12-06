"""Manifest validation."""

from __future__ import annotations

from pathlib import Path

import tomlkit

from .features import _feature_table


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
    if "dev-dependencies" in document:
        raise SystemExit(
            "pllvm: [dev-dependencies] is not supported; declare test-only "
            "packages in [dependencies]"
        )
    if "target" in document:
        raise SystemExit("pllvm: target-specific dependency tables are not supported")
    workspace = document.get("workspace")
    if isinstance(workspace, dict) and workspace.get("dependencies"):
        raise SystemExit(
            "pllvm: [workspace.dependencies] is not supported; declare "
            "dependencies in each package manifest"
        )
    patches = document.get("patch", {})
    if not isinstance(patches, dict):
        raise SystemExit("pllvm: [patch] must be a table")
    for name, spec in patches.items():
        if not isinstance(spec, dict) or not spec:
            raise SystemExit(f"pllvm: patch '{name}' must be a non-empty table")
        if "git" not in spec and "path" not in spec:
            raise SystemExit(f"pllvm: patch '{name}' must use a git or path source")
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        raise SystemExit("pllvm: [dependencies] must be a table")
    for dep, spec in dependencies.items():
        if isinstance(spec, str):
            patched = dep in patches
            if not patched:
                raise SystemExit(
                    f"pllvm: dependency '{dep}' uses a version requirement, "
                    "but no registry is available; use a git or path dependency "
                    "or provide a [patch] entry"
                )
            continue
        if not isinstance(spec, dict):
            raise SystemExit(f"pllvm: dependency '{dep}' must be a table")
        if not spec:
            raise SystemExit(f"pllvm: dependency '{dep}' is empty")
        if "version" in spec:
            raise SystemExit(
                f"pllvm: dependency '{dep}' uses a version requirement, but "
                "no registry is available; use a git or path dependency"
            )
        if "git" not in spec and "path" not in spec:
            actual = str(spec.get("package", dep))
            if dep not in patches and actual not in patches:
                raise SystemExit(
                    f"pllvm: dependency '{dep}' must use a git or path source"
                )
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
        if "git" not in spec and "path" not in spec:
            raise SystemExit(
                f"pllvm: build dependency '{dep}' must use a git or path source"
            )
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
