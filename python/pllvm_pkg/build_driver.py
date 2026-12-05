# SPDX-License-Identifier: Apache-2.0
"""Run a package build script under the selected Python interpreter.

The driver is intentionally standalone: it only needs the standard library so
that ``pllvm build --python <interpreter>`` can use an interpreter other than
the one running the package tool.
"""

from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path


class BuildContext:
    def __init__(self, data: dict) -> None:
        self.api_version = 1
        self.package = data["package"]
        self.profile = data["profile"]
        self.target = data["target"]
        self.out_dir = Path(data["out_dir"])
        self.cfgs = [str(item) for item in data["cfgs"]]
        self.env = dict(data["env"])
        self.extra_objects: list[str] = []
        self.extra_libs: list[str] = []
        self.link_search_paths: list[str] = []
        self.rerun_paths: list[str] = []
        self.rerun_env: list[str] = []
        self.build_dependencies = {
            str(key): str(value)
            for key, value in data.get("build_dependencies", {}).items()
        }
        self.default_called = False
        self._root = Path(data["root"])
        self._flags = [str(item) for item in data["flags"]]
        self._compiler = data["compiler"]
        self.targets = [dict(item) for item in data.get("targets", [])]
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
            self._compiler,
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
        destination = self.out_dir / name
        if os.name == "nt" and not destination.suffix:
            destination = destination.with_suffix(".exe")
        inputs = list(objects or [])
        for index, item in enumerate(inputs):
            path = Path(item)
            if not path.is_absolute():
                inputs[index] = str(self._root / path)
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
        if self.default_called:
            return
        windows_target = False
        if self.target:
            lower = str(self.target).lower()
            windows_target = any(word in lower for word in ("windows", "msvc", "mingw"))
        else:
            windows_target = os.name == "nt"
        for target in self.targets:
            name = str(target["name"])
            source = self._root / str(target["source"])
            output = self.out_dir / str(target.get("output", name))
            if not target.get("library") and os.name == "nt" and not output.suffix:
                output = output.with_suffix(".exe")
            output.parent.mkdir(parents=True, exist_ok=True)
            include_dir = self.out_dir / "include"
            include_dir.mkdir(parents=True, exist_ok=True)
            interface = self.out_dir / "cache" / f"{name}.plli"
            before = {path: path.stat().st_mtime_ns for path in include_dir.glob("*.h")}
            command = [
                self._compiler,
                str(source),
                "--module-path",
                str(target["module"]),
                "-o",
                str(output),
                "--emit-header-dir",
                str(include_dir),
                "--cache-dir",
                str(self.out_dir / "cache" / name),
            ]
            if target.get("library"):
                command.insert(2, "--emit-obj")
                interface.parent.mkdir(parents=True, exist_ok=True)
                command.extend(["--emit-interface", str(interface)])
            command.extend(self._flags)
            for flag in target.get("extra_flags", []):
                command.append(str(flag))
            for cfg in self.cfgs:
                command.extend(["--cfg", str(cfg)])
            if target.get("subsystem") and windows_target:
                command.extend(["--subsystem", str(target["subsystem"])])
            if not target.get("library"):
                for object_path in self.extra_objects:
                    command.extend(["--link-object", str(object_path)])
                for library in self.extra_libs:
                    command.extend(["-l", str(library)])
                for path in self.link_search_paths:
                    command.extend(["-L", str(path)])
            self.run(command)
            if not output.exists():
                if "--check" in self._flags:
                    continue
                raise SystemExit(f"pllvm: default build did not produce '{output}'")
            self.built[name] = str(output)
            header = include_dir / f"{name}.h"
            if not header.exists():
                generated = [
                    path
                    for path in include_dir.glob("*.h")
                    if before.get(path) != path.stat().st_mtime_ns
                ]
                if len(generated) == 1:
                    header = generated[0]
            if header.exists():
                self.headers[name] = str(header)
            if target.get("library") and interface.exists():
                self.interfaces[name] = str(interface)
        self.default_called = True


def main() -> int:
    if len(sys.argv) != 4:
        sys.stderr.write(
            "usage: build_driver.py <script> <context.json> <result.json>\n"
        )
        return 2
    script = Path(sys.argv[1])
    context_path = Path(sys.argv[2])
    result_path = Path(sys.argv[3])
    data = json.loads(context_path.read_text())
    context = BuildContext(data)
    spec = importlib.util.spec_from_file_location("pllvm_user_build", script)
    if spec is None or spec.loader is None:
        sys.stderr.write(f"pllvm: cannot load build script '{script}'\n")
        return 1
    module = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(script.parent))
    spec.loader.exec_module(module)
    build_function = getattr(module, "build", None)
    if build_function is None:
        sys.stderr.write(f"pllvm: build script '{script}' does not define build(ctx)\n")
        return 1
    build_function(context)
    result_path.write_text(
        json.dumps(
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
            }
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
