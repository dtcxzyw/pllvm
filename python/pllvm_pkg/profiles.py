"""Build profiles."""

from __future__ import annotations

import tomlkit


def _merge_profile_tables(base: dict, override: dict) -> dict:
    result = dict(base)
    for key, value in override.items():
        if (
            key == "package"
            and isinstance(value, dict)
            and isinstance(result.get(key), dict)
        ):
            packages = dict(result[key])
            packages.update(value)
            result[key] = packages
        else:
            result[key] = value
    return result


def resolve_profile(
    document: tomlkit.TOMLDocument,
    name: str,
    package_name: str | None = None,
    workspace_document=None,
) -> dict:
    table: dict = {}
    if workspace_document is not None:
        workspace_profiles = workspace_document.get("profile", {})
        if isinstance(workspace_profiles, dict):
            for profile, raw in workspace_profiles.items():
                if isinstance(raw, dict):
                    table[str(profile)] = dict(raw)
    own_profiles = document.get("profile", {})
    if isinstance(own_profiles, dict):
        for profile, raw in own_profiles.items():
            if isinstance(raw, dict):
                table[str(profile)] = _merge_profile_tables(
                    table.get(str(profile), {}), raw
                )
    builtins = {
        "dev": {"opt-level": 0, "debug": False, "debug-assertions": True},
        "release": {"opt-level": 2, "debug": False, "debug-assertions": False},
        "bench": {"opt-level": 3, "debug": False, "debug-assertions": False},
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
            if key not in ("inherits", "package"):
                result[key] = value
        overrides = raw.get("package", {})
        if package_name and isinstance(overrides, dict):
            override = overrides.get(package_name)
            if isinstance(override, dict):
                for key, value in override.items():
                    if key != "inherits":
                        result[key] = value
        active.remove(profile)
        return result

    return resolve(name)


def _profile_cfg_flags(profile: str, profile_config: dict) -> list[str]:
    """Return the cfgs implied by the active profile and its cfg table."""
    profile_cfgs = profile_config.get("cfg", {})
    if not isinstance(profile_cfgs, dict):
        profile_cfgs = {}
    debug_assertions = profile_config.get(
        "debug-assertions", profile_config.get("debug_assertions", False)
    )
    for key in ("debug-assertions", "debug_assertions"):
        if key in profile_cfgs:
            debug_assertions = profile_cfgs[key]
    if not isinstance(debug_assertions, bool):
        debug_assertions = str(debug_assertions).lower() in ("true", "1", "yes", "on")
    flags = [f"profile={profile}"]
    if debug_assertions:
        flags.append("debug_assertions")
    for key, value in profile_cfgs.items():
        if key in ("profile", "debug-assertions", "debug_assertions"):
            continue
        if isinstance(value, bool):
            value = "true" if value else "false"
        flags.append(f"{key}={value}")
    return flags
