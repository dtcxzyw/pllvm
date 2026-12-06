"""Compile-time feature resolution."""

from __future__ import annotations

from pathlib import Path

from .dependencies import (
    _dependency_root,
    _effective_dependency,
    active_dependency_declarations,
    active_dependency_map,
    declared_dependency_map,
)
from .workspace import MANIFEST, load_manifest


class FeatureSelection:
    def __init__(self) -> None:
        self.active: set[str] = set()
        self.dep_features: dict[str, set[str]] = {}
        self.enabled_dependencies: set[str] = set()


def _feature_table(document) -> dict[str, list[str]]:
    table = document.get("features", {})
    if not isinstance(table, dict):
        raise SystemExit("pllvm: [features] must be a table")
    result: dict[str, list[str]] = {}
    for name, entries in table.items():
        if not isinstance(entries, list) or any(
            not isinstance(entry, str) for entry in entries
        ):
            raise SystemExit(f"pllvm: feature '{name}' must be an array of strings")
        result[str(name)] = [str(entry) for entry in entries]
    return result


def _optional_dependencies(
    document,
    target: str | None = None,
    include_dev: bool = False,
    include_build: bool = True,
) -> dict[str, dict]:
    dependencies = active_dependency_map(
        document,
        target=target,
        include_dev=include_dev,
        include_build=include_build,
    )
    optional: dict[str, dict] = {}
    for name, spec in dependencies.items():
        if isinstance(spec, dict) and spec.get("optional") is True:
            optional[name] = spec
    return optional


def _implicit_features(
    declared: dict[str, list[str]], optional: dict[str, dict]
) -> set[str]:
    explicit = set()
    for entries in declared.values():
        for entry in entries:
            if entry.startswith("dep:"):
                explicit.add(entry[4:])
    return {name for name in optional if name not in explicit and name not in declared}


def _split_feature_list(values) -> list[str]:
    if values is None:
        return []
    if isinstance(values, str):
        values = [values]
    result: list[str] = []
    for value in values:
        for part in str(value).replace(",", " ").split():
            if part:
                result.append(part)
    return result


def resolve_features(
    document,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
    target: str | None = None,
    include_dev: bool = False,
    include_build: bool = True,
) -> FeatureSelection:
    declared = _feature_table(document)
    dependencies = active_dependency_map(
        document,
        target=target,
        include_dev=include_dev,
        include_build=include_build,
    )
    known_dependencies = declared_dependency_map(document)
    optional = {
        name: spec
        for name, spec in dependencies.items()
        if isinstance(spec, dict) and spec.get("optional") is True
    }
    implicit = _implicit_features(declared, optional)
    available = set(declared) | implicit
    selection = FeatureSelection()
    selection.enabled_dependencies = {
        name
        for name, spec in dependencies.items()
        if not (isinstance(spec, dict) and spec.get("optional") is True)
    }

    queue: list[str] = []
    deferred_weak: list[str] = []

    def enable_dependency(name: str) -> None:
        if name not in known_dependencies:
            raise SystemExit(f"pllvm: feature refers to unknown dependency '{name}'")
        if name in dependencies:
            selection.enabled_dependencies.add(name)

    def activate(feature: str) -> None:
        if feature in selection.active:
            return
        if feature not in available:
            raise SystemExit(f"pllvm: unknown feature '{feature}'")
        selection.active.add(feature)
        if feature in implicit:
            selection.enabled_dependencies.add(feature)
        queue.extend(declared.get(feature, []))

    def request(token: str) -> None:
        if token.startswith("dep:"):
            enable_dependency(token[4:])
            return
        if "/" in token:
            dependency, feature = token.split("/", 1)
            weak = dependency.endswith("?")
            if weak:
                dependency = dependency[:-1]
            if dependency not in known_dependencies:
                raise SystemExit(
                    f"pllvm: feature '{token}' refers to unknown dependency "
                    f"'{dependency}'"
                )
            if dependency not in dependencies:
                # The dependency belongs to an inactive target or to another
                # dependency kind in this build.
                return
            if weak and dependency not in selection.enabled_dependencies:
                # The dependency may still be enabled by a feature that has
                # not been processed yet, so retry after the queue drains.
                deferred_weak.append(token)
                return
            enable_dependency(dependency)
            if feature:
                selection.dep_features.setdefault(dependency, set()).add(feature)
            return
        activate(token)

    def drain_queue() -> None:
        while queue:
            request(queue.pop(0))

    if all_features:
        for feature in sorted(available):
            queue.append(feature)
    elif not no_default_features and "default" in declared:
        queue.append("default")
    for token in _split_feature_list(requested):
        request(token)
    drain_queue()
    while deferred_weak:
        before = (set(selection.active), set(selection.enabled_dependencies))
        pending, deferred_weak[:] = list(deferred_weak), []
        for token in pending:
            request(token)
        drain_queue()
        if (
            set(selection.active),
            set(selection.enabled_dependencies),
        ) == before and deferred_weak:
            break
    for name in available:
        if name in selection.active and name in implicit:
            selection.enabled_dependencies.add(name)
    return selection


def dependency_feature_requests(
    spec, selection: FeatureSelection, name: str
) -> tuple[list[str], bool]:
    requested = set(selection.dep_features.get(name, set()))
    configured = spec.get("features", []) if isinstance(spec, dict) else []
    requested.update(_split_feature_list(configured))
    defaults = True
    if isinstance(spec, dict):
        defaults = bool(spec.get("default-features", True))
    return sorted(requested), defaults


def _plan_feature_requests(
    requests: dict[Path, dict], patches: dict, offline: bool
) -> dict[Path, FeatureSelection]:
    plans: dict[Path, FeatureSelection] = {}
    queue = list(requests)
    while queue:
        package_root = queue.pop(0)
        request = requests[package_root]
        manifest_path = package_root / MANIFEST
        if not manifest_path.exists():
            raise SystemExit(f"pllvm: package '{package_root}' has no {MANIFEST}")
        package_document = load_manifest(manifest_path)
        package_target = request.get("target")
        package_dev = bool(request.get("dev", False))
        selection = resolve_features(
            package_document,
            sorted(request["features"]),
            request["all"],
            not request["defaults"],
            target=package_target,
            include_dev=package_dev,
        )
        plans[package_root] = selection
        for declaration in active_dependency_declarations(
            package_document,
            target=package_target,
            include_dev=package_dev,
            include_build=True,
        ):
            name = declaration.name
            effective, _ = _effective_dependency(name, declaration.spec, patches)
            if not isinstance(effective, dict):
                continue
            if effective.get("optional") is True and (
                name not in selection.enabled_dependencies
            ):
                continue
            dependency_root = _dependency_root(
                package_root, name, effective, offline
            ).resolve()
            features, defaults = dependency_feature_requests(effective, selection, name)
            child_target = None if declaration.kind == "build" else package_target
            entry = requests.get(dependency_root)
            if entry is None:
                entry = {
                    "features": set(),
                    "all": False,
                    "defaults": False,
                    "dev": False,
                    "target": child_target,
                }
                requests[dependency_root] = entry
            added = False
            for feature in features:
                if feature not in entry["features"]:
                    entry["features"].add(feature)
                    added = True
            if defaults and not entry["defaults"]:
                entry["defaults"] = True
                added = True
            if added and dependency_root not in queue:
                queue.append(dependency_root)
    return plans


def plan_feature_graph(
    root: Path,
    document,
    patches: dict,
    offline: bool,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
    include_dev: bool = False,
    target: str | None = None,
) -> dict[Path, FeatureSelection]:
    """Resolve features for the whole graph, unioning requests per package."""
    requests: dict[Path, dict] = {
        root.resolve(): {
            "features": set(_split_feature_list(requested)),
            "all": all_features,
            "defaults": not no_default_features,
            "dev": include_dev,
            "target": target,
        }
    }
    return _plan_feature_requests(requests, patches, offline)


def plan_workspace_features(
    members: list[Path],
    patches: dict,
    offline: bool,
    requested=None,
    all_features: bool = False,
    no_default_features: bool = False,
    include_dev: bool = False,
    target: str | None = None,
) -> dict[Path, FeatureSelection]:
    requests: dict[Path, dict] = {}
    for member in members:
        requests[member.resolve()] = {
            "features": set(_split_feature_list(requested)),
            "all": all_features,
            "defaults": not no_default_features,
            "dev": include_dev,
            "target": target,
        }
    return _plan_feature_requests(requests, patches, offline)


def _feature_cfgs(selection: FeatureSelection) -> list[str]:
    return [f"feature={name}" for name in sorted(selection.active)]
