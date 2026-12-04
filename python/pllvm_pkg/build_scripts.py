"""Custom build script execution and caching."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from .workspace import LOCKFILE, MANIFEST, _hash_tree, compiler, host_executable


class BuildContext:
    def __init__(
        self,
        root: Path,
        package: str,
        profile: str,
        target: str | None,
        out_dir: Path,
        cfgs: list[str],
        env: dict[str, str],
        flags: list[str],
    ):
        self.api_version = 1
        self.package = package
        self.profile = profile
        self.target = target or ""
        self.out_dir = out_dir
        self.cfgs = cfgs
        self.env = env
        self.extra_objects: list[str] = []
        self.extra_libs: list[str] = []
        self.link_search_paths: list[str] = []
        self.rerun_paths: list[str] = []
        self.rerun_env: list[str] = []
        self.build_dependencies: dict[str, str] = {}
        self.default_called = False
        self._root = root
        self._flags = flags
        self.targets: list[dict] = []
        self.built: dict[str, str] = {}
        self.headers: dict[str, str] = {}
        self.interfaces: dict[str, str] = {}

    def run(
        self,
        command: list[str],
        cwd: str | None = None,
        env: dict[str, str] | None = None,
        check: bool = True,
    ) -> int:
        merged_env = self.env
        if env:
            merged_env = dict(self.env)
            merged_env.update(env)
        directory = self._root if cwd is None else self._root / cwd
        result = subprocess.run(
            [str(item) for item in command], cwd=directory, env=merged_env
        )
        if check and result.returncode != 0:
            raise SystemExit(result.returncode)
        return result.returncode

    def compile(
        self,
        source: str,
        module: str | None = None,
        out: str | None = None,
        flags: list[str] | None = None,
    ) -> Path:
        source_path = self._root / source
        stem = source_path.stem
        module_name = module or stem
        if "." not in module_name:
            module_name = f"{self.package}.{module_name}"
        destination = Path(out) if out else self.out_dir / f"{stem}.o"
        if not destination.is_absolute():
            destination = self._root / destination
        destination.parent.mkdir(parents=True, exist_ok=True)
        command = [
            compiler(),
            str(source_path),
            "--module-path",
            module_name,
            "--emit-obj",
            "-o",
            str(destination),
            *self._flags,
        ]
        if flags:
            command.extend(flags)
        for cfg in self.cfgs:
            command.extend(["--cfg", cfg])
        self.run(command)
        self.extra_objects.append(str(destination))
        return destination

    def link(
        self,
        name: str,
        objects: list[str] | None = None,
        libs: list[str] | None = None,
        flags: list[str] | None = None,
    ) -> Path:
        destination = host_executable(self.out_dir / name)
        inputs = list(objects or [])
        for item in inputs:
            path = Path(item)
            if not path.is_absolute():
                inputs[inputs.index(item)] = str(self._root / path)
        command = ["clang", *inputs, "-o", str(destination)]
        for library in libs or []:
            command.append(f"-l{library}")
        if flags:
            command.extend(flags)
        self.run(command)
        return destination

    def link_search(self, path: str) -> None:
        self.link_search_paths.append(path)

    def rerun_if_changed(self, path: str) -> None:
        self.rerun_paths.append(path)

    def rerun_if_env_changed(self, name: str) -> None:
        self.rerun_env.append(name)

    def default_build(self) -> None:
        self.default_called = True


def resolve_build_python(selected: str | None) -> str:
    candidate = selected
    if not candidate:
        candidate = shutil.which("python3") or sys.executable
    elif os.sep in candidate:
        candidate = str(Path(candidate))
    else:
        found = shutil.which(candidate)
        if not found:
            raise SystemExit(f"pllvm: Python interpreter '{selected}' was not found")
        candidate = found
    try:
        probe = subprocess.run(
            [
                candidate,
                "-c",
                "import sys; raise SystemExit(0 if sys.version_info >= (3, 11) else 1)",
            ],
            capture_output=True,
        )
    except OSError:
        raise SystemExit(
            f"pllvm: Python interpreter '{candidate}' was not found"
        ) from None
    if probe.returncode != 0:
        raise SystemExit(f"pllvm: '{candidate}' is not Python 3.11 or newer")
    return candidate


def _hash_file(path: Path) -> str:
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return "<missing>"


def _hash_path(path: Path) -> str:
    if path.is_dir():
        digest = hashlib.sha256()
        _hash_tree(digest, path)
        return digest.hexdigest()
    return _hash_file(path)


def _default_build_inputs(root: Path) -> list[Path]:
    inputs: list[Path] = []
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        relative = path.relative_to(root)
        if relative.parts and relative.parts[0] in ("build", "vendor", ".git"):
            continue
        inputs.append(path)
    return inputs


def _build_script_cache_path(output_dir: Path) -> Path:
    return output_dir / "build-script.json"


def load_build_script_cache(script: Path, root: Path, output_dir: Path) -> dict | None:
    path = _build_script_cache_path(output_dir)
    if not path.exists():
        return None
    try:
        data = json.loads(path.read_text())
    except (OSError, ValueError):
        return None
    if str(data.get("script")) != str(script):
        return None
    for item in data.get("inputs", []):
        candidate = Path(str(item["path"]))
        if _hash_path(candidate) != item.get("hash"):
            return None
    for item in data.get("env", []):
        if os.environ.get(str(item["name"]), "<unset>") != item.get("value"):
            return None
    result = data.get("result", {})
    for object_path in result.get("extra_objects", []):
        if not Path(str(object_path)).exists():
            return None
    return result


def save_build_script_cache(
    script: Path, root: Path, output_dir: Path, context: BuildContext, result: dict
) -> None:
    tracked = (
        list(context.rerun_paths)
        if context.rerun_paths
        else [str(path) for path in _default_build_inputs(root)]
    )
    seen: set[str] = set()
    inputs = []
    for item in [str(root / MANIFEST), str(root / LOCKFILE), str(script), *tracked]:
        path = Path(item)
        if not path.is_absolute():
            path = root / path
        key = str(path)
        if key in seen:
            continue
        seen.add(key)
        inputs.append({"path": key, "hash": _hash_path(path)})
    environment = [
        {"name": name, "value": os.environ.get(name, "<unset>")}
        for name in context.rerun_env
    ]
    _build_script_cache_path(output_dir).write_text(
        json.dumps(
            {
                "script": str(script),
                "inputs": inputs,
                "env": environment,
                "result": result,
            },
            indent=2,
        )
    )


def apply_build_script_result(context: BuildContext, data: dict) -> None:
    context.cfgs[:] = [str(item) for item in data["cfgs"]]
    context.extra_objects.extend(str(item) for item in data["extra_objects"])
    context.extra_libs.extend(str(item) for item in data["extra_libs"])
    context.link_search_paths.extend(
        str(item) for item in data.get("link_search_paths", [])
    )
    context.rerun_paths.extend(str(item) for item in data.get("rerun_paths", []))
    context.rerun_env.extend(str(item) for item in data.get("rerun_env", []))
    context.default_called = bool(data["default_called"])
    context.built = {
        str(key): str(value) for key, value in data.get("built", {}).items()
    }
    context.headers = {
        str(key): str(value) for key, value in data.get("headers", {}).items()
    }
    context.interfaces = {
        str(key): str(value) for key, value in data.get("interfaces", {}).items()
    }
    context.build_dependencies = {
        str(key): str(value)
        for key, value in data.get("build_dependencies", {}).items()
    }


def run_build_script(
    script: Path, context: BuildContext, python: str | None = None
) -> None:
    interpreter = resolve_build_python(python)
    driver = Path(__file__).with_name("build_driver.py")
    with tempfile.TemporaryDirectory(prefix="pllvm-build-") as directory:
        context_path = Path(directory) / "context.json"
        result_path = Path(directory) / "result.json"
        context_path.write_text(
            json.dumps(
                {
                    "root": str(context._root),
                    "package": context.package,
                    "profile": context.profile,
                    "target": context.target,
                    "out_dir": str(context.out_dir),
                    "cfgs": context.cfgs,
                    "env": context.env,
                    "flags": context._flags,
                    "compiler": compiler(),
                    "targets": context.targets,
                    "build_dependencies": context.build_dependencies,
                }
            )
        )
        result = subprocess.run(
            [
                interpreter,
                str(driver),
                str(script),
                str(context_path),
                str(result_path),
            ],
            cwd=context._root,
            env=context.env,
        )
        if result.returncode != 0:
            raise SystemExit(result.returncode)
        data = json.loads(result_path.read_text())
    apply_build_script_result(context, data)
