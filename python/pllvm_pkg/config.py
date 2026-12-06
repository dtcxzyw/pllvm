"""Cargo-style configuration files, environment overrides, and aliases.

Configuration is read from ``.pllvm/config.toml`` files found by walking from
the working directory to the filesystem root and from
``$PLLVM_HOME/config.toml``. Files closer to the working directory override
farther ones, environment variables override files, and ``--config
KEY=VALUE`` overrides environment variables.
"""

from __future__ import annotations

import os
import re
import shlex
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path

import tomlkit

CONFIG_DIRECTORY = ".pllvm"

CONFIG_FILE = "config.toml"

DEFAULT_TARGET_DIR = "build"

_COLOR_VALUES = ("auto", "always", "never")

_BUILD_KEYS = frozenset(("target-dir", "jobs", "target", "compile-flags"))

_TARGET_KEYS = frozenset(("linker", "runner", "ar", "compile-flags"))

_ENV_KEYS = frozenset(("value", "force", "relative"))

_NET_KEYS = frozenset(("offline",))

_TERM_KEYS = frozenset(("color", "verbose", "quiet"))

_INTERPOLATION = re.compile(
    r"\$(?:\{([A-Za-z_][A-Za-z0-9_]*)\}|([A-Za-z_][A-Za-z0-9_]*))"
)

_TRUE_VALUES = frozenset(("1", "true", "yes", "on"))

_FALSE_VALUES = frozenset(("0", "false", "no", "off"))


@dataclass(frozen=True)
class EnvEntry:
    """One ``[env]`` entry after interpolation."""

    value: str
    force: bool = False
    relative: bool = False
    directory: Path | None = None


@dataclass(frozen=True)
class TargetSettings:
    """Configuration that applies to one target triple."""

    linker: str | None = None
    runner: tuple[str, ...] = ()
    ar: str | None = None
    compile_flags: tuple[str, ...] = ()


@dataclass
class Config:
    """Merged configuration from every source."""

    target_dir: Path | None = None
    jobs: int | None = None
    target: str | None = None
    compile_flags: tuple[str, ...] = ()
    targets: dict[str, TargetSettings] = field(default_factory=dict)
    env: dict[str, EnvEntry] = field(default_factory=dict)
    aliases: dict[str, str] = field(default_factory=dict)
    offline: bool | None = None
    color: str | None = None
    verbose: bool | None = None
    quiet: bool | None = None
    loaded_files: tuple[Path, ...] = ()


_ACTIVE_CONFIG: Config | None = None


def config_home(env: Mapping[str, str] | None = None) -> Path:
    """Return ``$PLLVM_HOME`` or ``~/.pllvm``."""
    environment = os.environ if env is None else env
    configured = environment.get("PLLVM_HOME")
    if configured:
        return Path(configured).expanduser().resolve()
    return Path.home() / CONFIG_DIRECTORY


def discover_config_files(
    start: Path, env: Mapping[str, str] | None = None
) -> list[Path]:
    """Return config files from lowest to highest precedence."""
    files: list[Path] = []
    home = config_home(env) / CONFIG_FILE
    if home.is_file():
        files.append(home)
    ancestors: list[Path] = []
    current = start.resolve()
    while True:
        candidate = current / CONFIG_DIRECTORY / CONFIG_FILE
        if candidate.is_file():
            ancestors.append(candidate)
        if current.parent == current:
            break
        current = current.parent
    files.extend(reversed(ancestors))
    seen: set[Path] = set()
    unique: list[Path] = []
    for path in files:
        resolved = path.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        unique.append(path)
    return unique


def _fail(source: str, message: str) -> None:
    raise SystemExit(f"pllvm: {source}: {message}")


def _plain(value):
    unwrap = getattr(value, "unwrap", None)
    if callable(unwrap):
        return unwrap()
    if isinstance(value, Mapping):
        return {str(key): _plain(item) for key, item in value.items()}
    if isinstance(value, list):
        return [_plain(item) for item in value]
    return value


def _parse_file(path: Path) -> dict:
    try:
        return _plain(tomlkit.parse(path.read_text()))
    except (OSError, tomlkit.exceptions.ParseError) as error:
        raise SystemExit(f"pllvm: failed to parse config '{path}': {error}") from None


def _table(value, source: str, key: str) -> Mapping:
    if not isinstance(value, Mapping):
        _fail(source, f"'{key}' must be a table")
    return value


def _string(value, source: str, key: str) -> str:
    if not isinstance(value, str):
        _fail(source, f"'{key}' must be a string")
    return value


def _optional_string(value, source: str, key: str) -> str | None:
    if value is None:
        return None
    return _string(value, source, key)


def _boolean(value, source: str, key: str) -> bool:
    if not isinstance(value, bool):
        _fail(source, f"'{key}' must be a boolean")
    return value


def _integer(value, source: str, key: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        _fail(source, f"'{key}' must be an integer")
    return value


def _flag_list(value, source: str, key: str) -> tuple[str, ...]:
    if isinstance(value, str):
        try:
            return tuple(shlex.split(value))
        except ValueError as error:
            _fail(source, f"'{key}' is not a valid command line: {error}")
    if isinstance(value, list) and all(isinstance(item, str) for item in value):
        return tuple(value)
    _fail(source, f"'{key}' must be a string or a list of strings")
    raise AssertionError("unreachable")


def _interpolate(value: str, source: str, env: Mapping[str, str]) -> str:
    placeholder = "\0"
    value = value.replace("$$", placeholder)

    def replace(match: re.Match[str]) -> str:
        name = match.group(1) or match.group(2)
        if name not in env:
            _fail(source, f"environment variable '{name}' is not defined")
        return env[name]

    return _INTERPOLATION.sub(replace, value).replace(placeholder, "$")


def _merge_build(config: Config, table: Mapping, directory: Path, source: str) -> None:
    unknown = set(table) - _BUILD_KEYS
    if unknown:
        _fail(source, f"unknown [build] key '{sorted(unknown)[0]}'")
    if "target-dir" in table:
        value = _string(table["target-dir"], source, "build.target-dir")
        if not value:
            _fail(source, "'build.target-dir' must not be empty")
        path = Path(value).expanduser()
        if not path.is_absolute():
            path = directory / path
        config.target_dir = path
    if "jobs" in table:
        jobs = _integer(table["jobs"], source, "build.jobs")
        if jobs < 1:
            _fail(source, "'build.jobs' must be at least 1")
        config.jobs = jobs
    if "target" in table:
        config.target = _string(table["target"], source, "build.target")
    if "compile-flags" in table:
        config.compile_flags += _flag_list(
            table["compile-flags"], source, "build.compile-flags"
        )


def _merge_targets(config: Config, table: Mapping, source: str) -> None:
    for triple, raw in table.items():
        name = str(triple)
        entry = _table(raw, source, f"target.{name}")
        unknown = set(entry) - _TARGET_KEYS
        if unknown:
            _fail(
                source,
                f"unknown [target.{name}] key '{sorted(unknown)[0]}'",
            )
        previous = config.targets.get(name, TargetSettings())
        linker = previous.linker
        runner = previous.runner
        ar = previous.ar
        compile_flags = previous.compile_flags
        if "linker" in entry:
            linker = _optional_string(entry["linker"], source, f"target.{name}.linker")
        if "runner" in entry:
            value = _string(entry["runner"], source, f"target.{name}.runner")
            try:
                runner = tuple(shlex.split(value))
            except ValueError as error:
                _fail(source, f"target.{name}.runner is not valid: {error}")
            if not runner:
                _fail(source, f"'target.{name}.runner' must not be empty")
        if "ar" in entry:
            ar = _optional_string(entry["ar"], source, f"target.{name}.ar")
        if "compile-flags" in entry:
            compile_flags += _flag_list(
                entry["compile-flags"], source, f"target.{name}.compile-flags"
            )
        config.targets[name] = TargetSettings(
            linker=linker,
            runner=runner,
            ar=ar,
            compile_flags=compile_flags,
        )


def _merge_env(
    config: Config, table: Mapping, directory: Path, source: str, env: Mapping[str, str]
) -> None:
    for name, raw in table.items():
        key = str(name)
        if isinstance(raw, str):
            parsed = EnvEntry(
                _interpolate(raw, source, env),
                directory=directory,
            )
        elif isinstance(raw, Mapping):
            unknown = set(raw) - _ENV_KEYS
            if unknown:
                _fail(source, f"unknown [env] key '{sorted(unknown)[0]}'")
            if "value" not in raw:
                _fail(source, f"[env] entry '{key}' is missing 'value'")
            value = _string(raw["value"], source, f"env.{key}.value")
            force = _boolean(raw.get("force", False), source, f"env.{key}.force")
            relative = _boolean(
                raw.get("relative", False), source, f"env.{key}.relative"
            )
            parsed = EnvEntry(
                _interpolate(value, source, env),
                force=force,
                relative=relative,
                directory=directory,
            )
        else:
            _fail(source, f"[env] entry '{key}' must be a string or a table")
        config.env[key] = parsed


def _merge_aliases(config: Config, table: Mapping, source: str) -> None:
    for name, value in table.items():
        alias = str(name)
        if not alias or any(character.isspace() for character in alias):
            _fail(source, f"invalid alias name '{alias}'")
        if alias == "alias":
            _fail(source, "the 'alias' command cannot be aliased")
        if not isinstance(value, str):
            _fail(source, f"alias '{alias}' must be a string")
        config.aliases[alias] = value


def _merge_document(
    config: Config,
    document: Mapping,
    directory: Path,
    source: str,
    env: Mapping[str, str],
) -> None:
    if "build" in document:
        _merge_build(
            config, _table(document["build"], source, "build"), directory, source
        )
    if "target" in document:
        _merge_targets(config, _table(document["target"], source, "target"), source)
    if "env" in document:
        _merge_env(
            config, _table(document["env"], source, "env"), directory, source, env
        )
    if "alias" in document:
        _merge_aliases(config, _table(document["alias"], source, "alias"), source)
    if "net" in document:
        table = _table(document["net"], source, "net")
        unknown = set(table) - _NET_KEYS
        if unknown:
            _fail(source, f"unknown [net] key '{sorted(unknown)[0]}'")
        if "offline" in table:
            config.offline = _boolean(table["offline"], source, "net.offline")
    if "term" in document:
        table = _table(document["term"], source, "term")
        unknown = set(table) - _TERM_KEYS
        if unknown:
            _fail(source, f"unknown [term] key '{sorted(unknown)[0]}'")
        if "color" in table:
            color = _string(table["color"], source, "term.color")
            if color not in _COLOR_VALUES:
                _fail(
                    source,
                    f"invalid term.color '{color}'; expected auto, always, or never",
                )
            config.color = color
        if "verbose" in table:
            config.verbose = _boolean(table["verbose"], source, "term.verbose")
        if "quiet" in table:
            config.quiet = _boolean(table["quiet"], source, "term.quiet")


def parse_override(text: str) -> dict:
    """Parse one ``--config KEY=VALUE`` assignment into a nested table."""
    key, separator, raw = text.partition("=")
    key = key.strip()
    if not separator or not key:
        raise SystemExit(f"pllvm: --config expects KEY=VALUE, got '{text}'")
    raw = raw.strip()
    try:
        document = tomlkit.parse(f"{key} = {raw}")
        return _plain(document)
    except tomlkit.exceptions.ParseError:
        pass
    value: object = raw
    for part in reversed(key.split(".")):
        part = part.strip().strip("\"'")
        if not part:
            raise SystemExit(f"pllvm: --config has an empty key in '{text}'")
        value = {part: value}
    return value  # type: ignore[return-value]


def _environment_path(environment: Mapping[str, str], name: str) -> Path:
    value = environment[name]
    if not value:
        raise SystemExit(f"pllvm: ${name} must not be empty")
    return Path(value).expanduser().resolve()


def _environment_bool(environment: Mapping[str, str], name: str) -> bool:
    value = environment[name].strip().lower()
    if value in _TRUE_VALUES:
        return True
    if value in _FALSE_VALUES:
        return False
    raise SystemExit(f"pllvm: ${name} must be a boolean, got '{environment[name]}'")


def _apply_environment(config: Config, environment: Mapping[str, str]) -> None:
    if "PLLVM_TARGET_DIR" in environment:
        config.target_dir = _environment_path(environment, "PLLVM_TARGET_DIR")
    if "PLLVM_JOBS" in environment:
        raw = environment["PLLVM_JOBS"]
        try:
            jobs = int(raw)
        except ValueError:
            raise SystemExit(
                f"pllvm: $PLLVM_JOBS must be an integer, got '{raw}'"
            ) from None
        if jobs < 1:
            raise SystemExit("pllvm: $PLLVM_JOBS must be at least 1")
        config.jobs = jobs
    if "PLLVM_TARGET" in environment:
        config.target = environment["PLLVM_TARGET"]
    if "PLLVM_OFFLINE" in environment:
        config.offline = _environment_bool(environment, "PLLVM_OFFLINE")
    if "PLLVM_COLOR" in environment:
        color = environment["PLLVM_COLOR"]
        if color not in _COLOR_VALUES:
            raise SystemExit(
                f"pllvm: $PLLVM_COLOR must be auto, always, or never, got '{color}'"
            )
        config.color = color


def load_config(
    start: Path | None = None,
    cli_values: tuple[str, ...] | list[str] = (),
    env: Mapping[str, str] | None = None,
) -> Config:
    """Load and merge configuration for a working directory."""
    environment = dict(os.environ if env is None else env)
    directory = Path.cwd() if start is None else start
    config = Config()
    files = discover_config_files(directory, environment)
    for path in files:
        # Paths in config files are relative to the directory that contains
        # the .pllvm directory, not to .pllvm itself.
        _merge_document(
            config,
            _parse_file(path),
            path.parent.parent,
            str(path),
            environment,
        )
    config.loaded_files = tuple(files)
    _apply_environment(config, environment)
    for value in cli_values:
        _merge_document(
            config,
            parse_override(value),
            Path.cwd(),
            "--config",
            environment,
        )
    return config


def apply_environment(
    environment: Mapping[str, str],
    config: Config | None,
    process: Mapping[str, str] | None = None,
) -> dict[str, str]:
    """Apply ``[env]`` entries to a subprocess environment."""
    if config is None:
        return dict(environment)
    process_environment = os.environ if process is None else process
    result = dict(environment)
    for name, entry in config.env.items():
        if not entry.force and name in process_environment:
            continue
        value = entry.value
        if entry.relative:
            path = Path(value).expanduser()
            if not path.is_absolute() and entry.directory is not None:
                path = entry.directory / path
            value = str(path)
        result[name] = value
    return result


def target_settings(config: Config | None, target: str | None) -> TargetSettings:
    """Return the ``[target.<triple>]`` table that applies to a build."""
    if config is None or not config.targets:
        return TargetSettings()
    if target is None:
        from .workspace import host_target_triple

        target = host_target_triple()
    if not target:
        return TargetSettings()
    return config.targets.get(target, TargetSettings())


def active_config() -> Config:
    """Return the configuration selected by the CLI, or discover it lazily."""
    if _ACTIVE_CONFIG is not None:
        return _ACTIVE_CONFIG
    return load_config(Path.cwd())


def set_active_config(config: Config) -> None:
    global _ACTIVE_CONFIG
    _ACTIVE_CONFIG = config


def reset_active_config() -> None:
    global _ACTIVE_CONFIG
    _ACTIVE_CONFIG = None


def alias_config(argv: list[str], env: Mapping[str, str] | None = None) -> Config:
    """Load the configuration used to resolve an alias invocation."""
    overrides = [
        argv[index + 1]
        for index, argument in enumerate(argv[:-1])
        if argument == "--config"
    ]
    overrides.extend(
        argument.split("=", 1)[1]
        for argument in argv
        if argument.startswith("--config=")
    )
    return load_config(Path.cwd(), overrides, env)


def expand_alias(argv: list[str], config: Config) -> list[str]:
    """Expand the first argument through ``[alias]`` entries."""
    if not argv:
        return argv
    name = argv[0]
    if name.startswith("-") or name not in config.aliases:
        return argv
    seen: list[str] = []
    tail: list[str] = list(argv[1:])
    current = name
    while current in config.aliases:
        if current in seen:
            chain = " -> ".join([*seen, current])
            raise SystemExit(f"pllvm: alias cycle: {chain}")
        seen.append(current)
        command = config.aliases[current]
        try:
            expansion = shlex.split(command)
        except ValueError as error:
            raise SystemExit(
                f"pllvm: alias '{current}' is not a valid command line: {error}"
            ) from None
        if not expansion:
            raise SystemExit(f"pllvm: alias '{current}' expands to an empty command")
        if Path(expansion[0]).name in ("pllvm", "pllvm.exe"):
            expansion = expansion[1:]
            if not expansion:
                raise SystemExit(
                    f"pllvm: alias '{current}' expands to an empty command"
                )
        if expansion[0] == "alias":
            raise SystemExit(
                f"pllvm: alias '{current}' cannot invoke the 'alias' command"
            )
        tail = [*expansion[1:], *tail]
        current = expansion[0]
    return [current, *tail]
