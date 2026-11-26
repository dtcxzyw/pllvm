#!/usr/bin/env python3
"""Generate a normal pllvm project from an upstream C build.

A compiler wrapper records the upstream compile and link commands. portc turns
those C translation units into a pllvm package with pllvm.toml and
src/*.pll; the final build is the ordinary ``pllvm build`` command.

Usage:
  portc.py new libyaml --url URL --sha256 SHA \
      --configure './configure --disable-shared' --build 'make'
  portc.py generate work/libyaml/portc.toml
  portc.py build work/libyaml/portc.toml
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tomllib
import urllib.parse
import urllib.request
import zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field
from pathlib import Path

if __package__:
    from . import portlib
else:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import portlib

REPO_ROOT = Path(__file__).resolve().parents[2]
ROOT = REPO_ROOT / "work"
DEFAULT_JOBS = min(16, os.cpu_count() or 1)
SOURCE_SUFFIXES = {".c"}
LIBRARY_SUFFIXES = {".a", ".la", ".so", ".dylib", ".dll"}
LINK_STRIP = (
    "-flto",
    "-flto=*",
    "-fno-fat-lto-objects",
    "-Werror",
    "-Werror=*",
    "-Wfatal-errors",
    "-fuse-ld=*",
    "-Wl,-Map=*",
    "-Wl,--dependency-file=*",
    "-Wl,--out-implib=*",
)
COMPILE_STRIP = (
    "-flto",
    "-flto=*",
    "-fno-fat-lto-objects",
    "-Werror",
    "-Werror=*",
    "-Wfatal-errors",
    "-fsanitize=*",
    "-fprofile-*",
    "-fcoverage-*",
    "--coverage",
    "-fcf-protection",
    "-fcf-protection=*",
    "-fstack-clash-protection",
    "-fstack-protector",
    "-fstack-protector-*",
    "-fstack-check",
    "-fstack-check=*",
    "-march=*",
    "-mtune=*",
    "-mcpu=*",
    "-g",
    "-g0",
    "-g1",
    "-g2",
    "-g3",
    "-ggdb",
    "-ggdb*",
    "-gdwarf",
    "-gdwarf-*",
    "-gline-tables-only",
    "-gmlt",
    "-gpubnames",
    "-gsplit-dwarf",
    "-gz",
    "-gz=*",
    "-gcodeview",
)
FLAGS_WITH_VALUE = {
    "-I",
    "-isystem",
    "-idirafter",
    "-iquote",
    "-include",
    "-imacros",
    "-D",
    "-U",
    "-x",
    "-std",
    "-target",
    "--target",
}


class PortError(portlib.PortError):
    """A port step that cannot continue."""


def abspath(path: Path, cwd: Path | None = None) -> Path:
    if path.is_absolute():
        return Path(os.path.abspath(path))
    return Path(os.path.abspath((cwd or Path.cwd()) / path))


def artifact_relative(path: Path, manifest: Manifest) -> Path:
    build_root = manifest.native_src / manifest.native_build_dir
    try:
        return path.relative_to(build_root)
    except ValueError:
        return path.relative_to(manifest.native_src)


def is_under(path: Path, root: Path) -> bool:
    try:
        abspath(path).relative_to(abspath(root))
        return True
    except ValueError:
        return False


def matches(flag: str, patterns: tuple[str, ...] | list[str]) -> bool:
    return any(fnmatch.fnmatchcase(flag, pattern) for pattern in patterns)


def resolve_manifest(value: str) -> Path:
    path = Path(value)
    if path.is_dir():
        path = path / "portc.toml"
    if not path.exists() and not path.is_absolute() and "/" not in value:
        candidate = ROOT / value / "portc.toml"
        if candidate.exists():
            path = candidate
    path = path.resolve()
    if not path.exists():
        raise PortError(f"recipe not found: {path}")
    return path


def toml_string(value: str) -> str:
    return json.dumps(value, ensure_ascii=False)


def toml_list(values: list[str]) -> str:
    return "[" + ", ".join(toml_string(value) for value in values) + "]"


def toml_bool(value: object) -> str:
    return "true" if value else "false"


def as_list(value) -> list[str]:
    if isinstance(value, str):
        return [value]
    if isinstance(value, list):
        return [str(item) for item in value]
    return []


class Manifest:
    def __init__(self, path: Path):
        self.path = path
        self.dir = path.parent
        self.data = tomllib.loads(path.read_text())

    def section(self, name: str) -> dict:
        value = self.data.get(name, {})
        return value if isinstance(value, dict) else {}

    @property
    def name(self) -> str:
        return self.section("upstream").get("name") or self.dir.name

    @property
    def version(self) -> str:
        return self.section("upstream").get("version", "")

    @property
    def url(self) -> str:
        return self.section("upstream").get("url", "")

    @property
    def sha256(self) -> str:
        return self.section("upstream").get("sha256", "")

    @property
    def license(self) -> str:
        return self.section("upstream").get("license", "")

    @property
    def license_file(self) -> str:
        return self.section("upstream").get("license_file", "")

    @property
    def description(self) -> str:
        return self.section("upstream").get("description", "")

    @property
    def native_configure(self) -> list[str]:
        return as_list(self.section("native").get("configure", []))

    @property
    def native_build(self) -> list[str]:
        return as_list(self.section("native").get("build", []))

    @property
    def native_stamp(self) -> str:
        return self.section("native").get("stamp", "")

    @property
    def native_build_dir(self) -> str:
        return self.section("native").get("build_dir", "") or "."

    @property
    def native_cflags(self) -> str:
        return self.section("native").get("cflags", "")

    @property
    def native_env(self) -> dict[str, str]:
        return dict(self.section("native").get("env", {}))

    @property
    def translate_targets(self) -> list[str]:
        return as_list(self.section("translate").get("targets", []))

    @property
    def translate_cflags(self) -> list[str]:
        return as_list(self.section("translate").get("cflags", []))

    @property
    def translate_comments(self) -> bool:
        return bool(self.section("translate").get("comments", True))

    @property
    def translate_link_args(self) -> list[str]:
        return as_list(self.section("translate").get("link_args", []))

    @property
    def translate_macros(self) -> bool:
        return bool(self.section("translate").get("macros", True))

    @property
    def translate_fields(self) -> bool:
        return bool(self.section("translate").get("fields", True))

    @property
    def translate_strip(self) -> list[str]:
        return as_list(self.section("translate").get("strip", []))

    @property
    def translate_opt_level(self) -> str:
        level = self.section("translate").get("opt_level", "auto")
        if level == "auto":
            return level
        if not isinstance(level, str) or not re.fullmatch(
            r"-O(?:[0-3]|s|z|g|fast)?", level
        ):
            raise PortError("[translate] opt_level must be 'auto' or a clang -O flag")
        if level in ("-O", "-O0"):
            raise PortError(
                "[translate] opt_level cannot be -O0; optimized frontend IR is required"
            )
        return level

    @property
    def vendor(self) -> Path:
        return self.dir / "vendor"

    @property
    def build(self) -> Path:
        return self.dir / "build"

    @property
    def native_src(self) -> Path:
        return self.build / "native-src"


def sha256_file(path: Path) -> str:
    import hashlib

    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def fetch_project(manifest: Manifest, force: bool = False) -> None:
    vendor = manifest.vendor
    existing = []
    if vendor.exists():
        existing = [p for p in vendor.iterdir() if p.name != "PORTING.md"]
    if existing and not force:
        print(f"vendor: exists ({vendor})")
        return
    if not manifest.url:
        raise PortError("upstream.url is required to fetch the vendor tree")
    if force and vendor.exists():
        shutil.rmtree(vendor)

    download_dir = manifest.build / "download"
    download_dir.mkdir(parents=True, exist_ok=True)
    local_source = Path(manifest.url)
    if local_source.is_file():
        name = local_source.name
    else:
        name = Path(urllib.parse.urlparse(manifest.url).path).name or "source"
    archive = download_dir / name
    if not archive.exists() or force:
        print(f"fetch: {manifest.url}")
        if local_source.is_file():
            shutil.copyfile(local_source, archive)
        else:
            request = urllib.request.Request(
                manifest.url, headers={"User-Agent": "pllvm-portc/1"}
            )
            try:
                with (
                    urllib.request.urlopen(request, timeout=180) as response,
                    archive.open("wb") as handle,
                ):
                    shutil.copyfileobj(response, handle)
            except Exception as error:  # urllib raises several unrelated types
                raise PortError(f"download failed: {error}") from error
    digest = sha256_file(archive)
    if manifest.sha256 and digest != manifest.sha256:
        raise PortError(
            f"sha256 mismatch for {archive}:\n  expected {manifest.sha256}\n"
            f"  actual   {digest}"
        )
    print(f"fetch: sha256 {digest}")

    extract = manifest.build / "extract"
    if extract.exists():
        shutil.rmtree(extract)
    extract.mkdir(parents=True)
    if zipfile.is_zipfile(archive):
        with zipfile.ZipFile(archive) as bundle:
            bundle.extractall(extract)
    else:
        result = subprocess.run(
            ["tar", "-xf", str(archive), "-C", str(extract)],
            text=True,
            capture_output=True,
        )
        if result.returncode != 0:
            raise PortError(f"cannot extract {archive}:\n{result.stderr.strip()}")
    entries = list(extract.iterdir())
    root = entries[0] if len(entries) == 1 and entries[0].is_dir() else extract
    if vendor.exists():
        shutil.rmtree(vendor)
    if root == extract:
        extract.rename(vendor)
    else:
        root.rename(vendor)
        shutil.rmtree(extract, ignore_errors=True)
    shutil.rmtree(manifest.build / "extract", ignore_errors=True)
    if not vendor.is_dir():
        raise PortError("the archive did not contain a source directory")

    write_porting(manifest, digest)


def write_porting(manifest: Manifest, digest: str) -> None:
    license_file = manifest.license_file
    if not license_file:
        for candidate in ("LICENSE", "License", "COPYING", "COPYING.LIB"):
            if (manifest.vendor / candidate).exists():
                license_file = candidate
                break
    license_name = manifest.license or "see the upstream distribution"
    text = [
        f"# Vendored {manifest.name}",
        "",
        f"`vendor/` contains {manifest.name} {manifest.version}:".rstrip(),
        "",
        f"- URL: {manifest.url}",
        f"- SHA256: `{digest}`",
        f"- License: {license_name}",
    ]
    if license_file:
        text.append(f"\nThe license text is in `vendor/{license_file}`.")
    text.extend(
        [
            "",
            "The upstream release is unmodified. The port generator and build",
            "artifacts live outside `vendor/`.",
            "",
        ]
    )
    (manifest.vendor / "PORTING.md").write_text("\n".join(text))


WRAPPER_TEMPLATE = """#!/usr/bin/env python3
import json
import os
import shutil
import sys

tag = "TAG"
log = os.environ.get("PORTC_LOG")
if log:
    entry = {
        "cwd": os.getcwd(),
        "argv": sys.argv[1:],
        "tag": tag,
    }
    fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    os.write(fd, (json.dumps(entry) + "\\n").encode("utf-8"))
    os.close(fd)

real = os.environ.get("PORTC_REAL_" + tag.upper())
if not real:
    real = shutil.which("clang++" if tag == "cxx" else "clang")
if not real:
    sys.exit("portc: no real compiler configured")
os.execv(real, [real, *sys.argv[1:]])
"""


def write_wrappers(manifest: Manifest) -> tuple[Path, Path]:
    tools = manifest.build / "tools"
    tools.mkdir(parents=True, exist_ok=True)
    wrappers = []
    for tag in ("cc", "cxx"):
        path = tools / f"{tag}-log"
        path.write_text(WRAPPER_TEMPLATE.replace("TAG", tag))
        path.chmod(0o755)
        wrappers.append(path)
    return wrappers[0], wrappers[1]


def run_native_command(
    command: str,
    cwd: Path,
    env: dict[str, str],
    log_path: Path,
    verbose: bool,
) -> None:
    print(f"native: {command}")
    with log_path.open("a") as log:
        log.write(f"$ {command}\n")
        log.flush()
        result = subprocess.run(
            ["bash", "-c", command],
            cwd=cwd,
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        log.write(result.stdout)
        log.flush()
    if result.returncode != 0:
        tail = "\n".join(result.stdout.splitlines()[-80:])
        raise PortError(
            f"native command failed ({result.returncode}): {command}\n{tail}"
        )
    if verbose:
        for line in result.stdout.splitlines():
            print(f"  {line}")


def ensure_native(manifest: Manifest, args: argparse.Namespace) -> None:
    if args.skip_native:
        if not manifest.native_src.exists():
            raise PortError("--skip-native needs an existing build/native-src")
        return
    vendor = manifest.vendor
    if not vendor.exists():
        raise PortError("vendor tree is missing; run 'portc.py fetch' first")

    if args.rebuild_native:
        shutil.rmtree(manifest.native_src, ignore_errors=True)
        (manifest.build / "commands.jsonl").unlink(missing_ok=True)
        (manifest.build / "native.log").unlink(missing_ok=True)

    if not manifest.native_src.exists():
        print(f"native: copy vendor -> {manifest.native_src}")
        manifest.build.mkdir(parents=True, exist_ok=True)
        shutil.copytree(vendor, manifest.native_src, symlinks=True)

    cc_wrapper, cxx_wrapper = write_wrappers(manifest)
    clang = portlib.find_tool(args.clang, "clang", args.llvm_bin)
    clangxx = portlib.find_tool(args.cxx, "clang++", args.llvm_bin)
    log_path = manifest.build / "commands.jsonl"
    log_path.touch()

    env = dict(os.environ)
    env.update(manifest.native_env)
    env["CC"] = str(cc_wrapper)
    env["CXX"] = str(cxx_wrapper)
    env["PORTC_LOG"] = str(log_path)
    env["PORTC_REAL_CC"] = clang
    env["PORTC_REAL_CXX"] = clangxx
    if manifest.native_cflags:
        env["CFLAGS"] = manifest.native_cflags
        env["CXXFLAGS"] = manifest.native_cflags
    if args.jobs > 1:
        env.setdefault("MAKEFLAGS", f"-j{args.jobs}")

    substitutions = {
        "{cc}": str(cc_wrapper),
        "{cxx}": str(cxx_wrapper),
        "{cflags}": manifest.native_cflags,
        "{jobs}": str(args.jobs),
        "{native_src}": str(manifest.native_src),
    }

    def expand(command: str) -> str:
        for key, value in substitutions.items():
            command = command.replace(key, value)
        return command

    stamp = manifest.native_stamp
    configure_needed = bool(manifest.native_configure) and (
        args.reconfigure or not stamp or not (manifest.native_src / stamp).exists()
    )
    if configure_needed:
        for command in manifest.native_configure:
            run_native_command(
                expand(command),
                manifest.native_src,
                env,
                manifest.build / "native.log",
                args.verbose,
            )
    for command in manifest.native_build:
        run_native_command(
            expand(command),
            manifest.native_src,
            env,
            manifest.build / "native.log",
            args.verbose,
        )


@dataclass
class CompileCommand:
    source: Path
    native_object: Path
    cwd: Path
    argv: list[str]
    tag: str
    flags: list[str] = field(default_factory=list)
    rel_source: Path = Path()
    module: Module | None = None


@dataclass
class LinkCommand:
    cwd: Path
    argv: list[str]
    output: Path
    rel_output: Path
    tag: str


@dataclass
class Module:
    source: Path
    rel_source: Path
    module_path: str
    pll: Path
    obj: Path
    flags: list[str]
    command: CompileCommand


def option_value(argv: list[str], name: str) -> str | None:
    for index, item in enumerate(argv):
        if item == name and index + 1 < len(argv):
            return argv[index + 1]
        if item.startswith(name + "="):
            return item.split("=", 1)[1]
    return None


def find_source(argv: list[str], cwd: Path) -> Path | None:
    for item in reversed(argv):
        if item.startswith("-") or item == "-":
            continue
        path = Path(item)
        if path.suffix.lower() not in SOURCE_SUFFIXES:
            continue
        candidate = abspath(path, cwd)
        if candidate.exists():
            return candidate
    return None


def in_scratch_dir(path: Path) -> bool:
    parts = set(path.parts)
    if {"CMakeScratch", "CMakeTmp", "CompilerIdC", "CompilerIdCXX"} & parts:
        return True
    return path.name.startswith("conftest")


def parse_compile(
    cwd: Path, argv: list[str], tag: str, native_src: Path
) -> CompileCommand | None:
    source = find_source(argv, cwd)
    if source is None or not is_under(source, native_src):
        return None
    if in_scratch_dir(source):
        return None
    output = option_value(argv, "-o")
    if output is None:
        for item in argv:
            if item.startswith("-o") and len(item) > 2:
                output = item[2:]
                break
    if output is None:
        output = source.with_suffix(".o").name
    native_object = abspath(Path(output), cwd)
    if not is_under(native_object, native_src):
        return None
    if native_object.suffix not in (".o", ".lo"):
        return None
    if in_scratch_dir(native_object):
        return None
    return CompileCommand(
        source=source,
        native_object=native_object,
        cwd=cwd,
        argv=argv,
        tag=tag,
    )


def is_elf(path: Path) -> bool:
    try:
        with path.open("rb") as handle:
            return handle.read(4) == b"\x7fELF"
    except OSError:
        return False


def parse_link(
    cwd: Path, argv: list[str], tag: str, native_src: Path
) -> LinkCommand | None:
    if "-c" in argv or "-shared" in argv or "-r" in argv:
        return None
    output = option_value(argv, "-o")
    if output is None:
        return None
    native_output = abspath(Path(output), cwd)
    if not is_under(native_output, native_src):
        return None
    if in_scratch_dir(native_output):
        return None
    if (
        native_output.suffix in LIBRARY_SUFFIXES
        or ".so" in native_output.name
        or native_output.name == "a.out"
    ):
        return None
    if not native_output.is_file() or not os.access(native_output, os.X_OK):
        return None
    if native_output.suffix in (".sh", ".py"):
        return None
    if not is_elf(native_output):
        return None
    return LinkCommand(
        cwd=cwd,
        argv=argv,
        output=native_output,
        rel_output=native_output.relative_to(native_src),
        tag=tag,
    )


def find_sources(argv: list[str], cwd: Path, native_src: Path) -> list[Path]:
    result: list[Path] = []
    for item in argv:
        if item.startswith("-"):
            continue
        path = Path(item)
        if path.suffix.lower() != ".c":
            continue
        candidate = abspath(path, cwd)
        if candidate.exists() and is_under(candidate, native_src):
            result.append(candidate)
    return result


def parse_log(manifest: Manifest) -> tuple[list[CompileCommand], list[LinkCommand]]:
    log_path = manifest.build / "commands.jsonl"
    if not log_path.exists():
        raise PortError(f"missing command log: {log_path}")
    native_src = manifest.native_src
    compiles: dict[Path, CompileCommand] = {}
    links: dict[Path, LinkCommand] = {}
    skipped_cxx = 0
    for line in log_path.read_text().splitlines():
        try:
            entry = json.loads(line)
        except json.JSONDecodeError:
            continue
        try:
            cwd = abspath(Path(entry["cwd"]))
            argv = [str(item) for item in entry["argv"]]
            tag = str(entry.get("tag", "cc"))
        except (KeyError, TypeError):
            continue
        if not is_under(cwd, native_src):
            continue
        if "-c" in argv:
            if tag == "cxx":
                skipped_cxx += 1
                continue
            compile_command = parse_compile(cwd, argv, tag, native_src)
            if compile_command is not None:
                compiles[compile_command.native_object] = compile_command
        else:
            sources = find_sources(argv, cwd, native_src)
            if sources and tag == "cc":
                replacements: dict[str, Path] = {}
                for source in sources:
                    native_object = source.with_suffix(".o")
                    compile_argv = [*argv, "-c", "-o", str(native_object)]
                    compiles[native_object] = CompileCommand(
                        source=source,
                        native_object=native_object,
                        cwd=cwd,
                        argv=compile_argv,
                        tag=tag,
                    )
                    replacements[source.name] = native_object
                link_argv = [
                    str(replacements[Path(item).name])
                    if not item.startswith("-")
                    and Path(item).suffix.lower() == ".c"
                    and Path(item).name in replacements
                    else item
                    for item in argv
                ]
                link_command = parse_link(cwd, link_argv, tag, native_src)
                if link_command is not None:
                    link_command.rel_output = artifact_relative(
                        link_command.output, manifest
                    )
                    links[link_command.output] = link_command
                continue
            link_command = parse_link(cwd, argv, tag, native_src)
            if link_command is not None:
                link_command.rel_output = artifact_relative(
                    link_command.output, manifest
                )
                links[link_command.output] = link_command
    if skipped_cxx:
        print(f"warning: skipped {skipped_cxx} C++ command(s)")
    return list(compiles.values()), list(links.values())


def is_opt_flag(item: str) -> bool:
    return re.fullmatch(r"-O(?:[0-4]|s|z|g|fast)?", item) is not None


def derive_compile_flags(
    argv: list[str], extra: list[str], strip: list[str], opt_level: str
) -> list[str]:
    patterns = tuple(COMPILE_STRIP) + tuple(strip)
    flags: list[str] = []
    upstream_opt: list[str] = []
    index = 0
    while index < len(argv):
        item = argv[index]
        if item in ("-o", "-MF", "-MT", "-MQ"):
            index += 2
            continue
        if item in ("-c", "-M", "-MM", "-MD", "-MMD", "-MP", "-MG"):
            index += 1
            continue
        if item.startswith("-o") and len(item) > 2:
            index += 1
            continue
        if item.startswith(("-MF", "-MT", "-MQ")) and len(item) > 3:
            index += 1
            continue
        if is_opt_flag(item):
            upstream_opt.append(item)
            index += 1
            continue
        if item in FLAGS_WITH_VALUE and index + 1 < len(argv):
            flags.extend(argv[index : index + 2])
            index += 2
            continue
        if Path(item).suffix.lower() in SOURCE_SUFFIXES:
            index += 1
            continue
        if matches(item, patterns):
            index += 1
            continue
        flags.append(item)
        index += 1
    if opt_level == "auto":
        if upstream_opt:
            chosen = upstream_opt[-1]
            if chosen in ("-O", "-O0"):
                raise PortError(
                    "upstream uses -O0; configure an optimized build or "
                    "set [translate] opt_level"
                )
        else:
            chosen = "-O2"
    else:
        chosen = opt_level
    flags.extend(
        [
            chosen,
            "-Xclang",
            "-disable-llvm-passes",
            "-fno-discard-value-names",
            "-w",
        ]
    )
    flags.extend(extra)
    return flags


def sanitize_segment(value: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_-]", "_", value)
    return cleaned or "_"


def plan_modules(
    manifest: Manifest, compiles: list[CompileCommand]
) -> tuple[list[Module], dict[Path, Module]]:
    native_src = manifest.native_src
    extra = manifest.translate_cflags
    strip = manifest.translate_strip
    for command in compiles:
        command.flags = derive_compile_flags(
            command.argv, extra, strip, manifest.translate_opt_level
        )
        command.rel_source = command.source.relative_to(native_src)

    ordered = sorted(
        compiles,
        key=lambda command: (
            command.rel_source.as_posix(),
            tuple(command.flags),
        ),
    )
    unique: dict[tuple[Path, tuple[str, ...]], Module] = {}
    modules: list[Module] = []
    object_map: dict[Path, Module] = {}
    used_paths: set[str] = set()
    for command in ordered:
        key = (command.source, tuple(command.flags))
        if key in unique:
            module = unique[key]
            object_map[command.native_object] = module
            command.module = module
            continue

        relative = command.rel_source
        parts = [sanitize_segment(part) for part in relative.with_suffix("").parts]
        stem = parts[-1]
        parent = parts[:-1]
        module_path = ".".join([*parent, stem])
        suffix = 1
        while module_path in used_paths:
            suffix += 1
            stem = f"{parts[-1]}_{suffix}"
            module_path = ".".join([*parent, stem])
        used_paths.add(module_path)

        pll = manifest.build / "pll" / relative.parent / f"{stem}.pll"
        obj = (
            manifest.build / "obj" / artifact_relative(command.native_object, manifest)
        )
        module = Module(
            source=command.source,
            rel_source=relative,
            module_path=module_path,
            pll=pll,
            obj=obj,
            flags=command.flags,
            command=command,
        )
        command.module = module
        unique[key] = module
        modules.append(module)
        object_map[command.native_object] = module
    return modules, object_map


def module_header(
    manifest: Manifest,
    module: Module,
    digest: str,
    source_label: str,
    comments: bool,
) -> str:
    description = manifest.description or "ported to pllvm"
    source_note = (
        ";   - Upstream comments are copied ahead of the matching definitions.\n"
        if comments
        else ""
    )
    return (
        f"; {manifest.name} {manifest.version} - {description}\n"
        ";\n"
        f"; Upstream: {manifest.url}\n"
        f"; Source: {source_label} (sha256 {digest})\n"
        "; Builtin: @__FILE__\n"
        ";\n"
        "; Generated by tools/portc/portc.py. Edit the upstream source or the\n"
        "; manifest, not this file.\n"
        ";\n"
        "; Porting notes:\n"
        ";   - One C translation unit becomes one pllvm module; external symbols\n"
        ";     are resolved by the final link, matching the upstream build.\n"
        ";   - clang's module flags, debug info, and host target attributes are\n"
        ";     removed; loop metadata is preserved.\n" + source_note
    )


def source_label(manifest: Manifest, module: Module) -> str:
    relative = module.rel_source
    if (manifest.vendor / relative).exists():
        return relative.as_posix()
    return "generated/" + relative.as_posix()


def generate_modules(
    manifest: Manifest, modules: list[Module], args: argparse.Namespace
) -> None:
    clang = portlib.find_tool(args.clang, "clang", args.llvm_bin)
    pllvm = args.pllvm
    cache = manifest.build / "cache"

    def one(module: Module) -> tuple[Module, int]:
        digest = portlib.source_digest(module.source)
        placeholder = "__PLLVM_FILE_" + digest[:16] + "__"
        header = module_header(
            manifest,
            module,
            digest,
            source_label(manifest, module),
            manifest.translate_comments,
        )
        lines = portlib.generate_module(
            source=module.source,
            cwd=module.command.cwd,
            cflags=[*module.flags, f'-D__FILE__="{placeholder}"'],
            module_path=module.module_path,
            pll_path=module.pll,
            header=header,
            clang=clang,
            llvm_bin=args.llvm_bin,
            pllvm=pllvm,
            cache_dir=cache,
            prefix_map=str(manifest.native_src),
            builtin_file=(
                placeholder,
                module.pll.relative_to(manifest.dir).as_posix(),
            ),
            comments=manifest.translate_comments,
            macros=manifest.translate_macros,
            fields=manifest.translate_fields,
        )
        return module, lines

    failures: list[tuple[Module, Exception]] = []
    with ThreadPoolExecutor(max_workers=args.jobs) as executor:
        futures = {executor.submit(one, module): module for module in modules}
        for future in as_completed(futures):
            module = futures[future]
            try:
                _, lines = future.result()
            except Exception as error:
                failures.append((module, error))
                print(f"module: FAILED {module.rel_source}")
                continue
            print(
                f"module: {module.rel_source} -> {module.module_path} ({lines} lines)"
            )
    if failures:
        for module, error in failures:
            print(f"\n{module.rel_source}: {error}", file=sys.stderr)
        raise PortError(f"{len(failures)} module(s) failed")


def resolve_link_token(cwd: Path, token: str) -> Path | None:
    if token.startswith("-") or token == "":
        return None
    path = Path(token)
    if path.suffix not in (".o", ".a", ".la", ".dylib") and ".so" not in path.name:
        return None
    candidate = abspath(path, cwd)
    return candidate if candidate.exists() else None


def resolve_la(path: Path) -> Path | None:
    try:
        text = path.read_text()
    except OSError:
        return None
    match = re.search(r"^old_library='([^']+)'", text, re.MULTILINE)
    if match:
        candidate = path.parent / match.group(1)
        if candidate.exists():
            return candidate
    match = re.search(r"^library_names='([^']+)'", text, re.MULTILINE)
    if match:
        for name in match.group(1).split():
            candidate = path.parent / ".libs" / name
            if candidate.exists():
                return candidate
    return None


def link_include_dirs(argv: list[str], cwd: Path) -> list[Path]:
    dirs: list[Path] = []
    index = 0
    while index < len(argv):
        item = argv[index]
        if item == "-L" and index + 1 < len(argv):
            dirs.append(abspath(Path(argv[index + 1]), cwd))
            index += 2
            continue
        if item.startswith("-L") and len(item) > 2:
            dirs.append(abspath(Path(item[2:]), cwd))
        index += 1
    return dirs


def link_libraries(argv: list[str]) -> list[str]:
    libraries: list[str] = []
    index = 0
    while index < len(argv):
        item = argv[index]
        if item == "-l" and index + 1 < len(argv):
            libraries.append(argv[index + 1])
            index += 2
            continue
        if item.startswith("-l") and len(item) > 2:
            libraries.append(item[2:])
        index += 1
    return libraries


def archive_objects(
    manifest: Manifest,
    archive: Path,
    object_map: dict[Path, Module],
    args: argparse.Namespace,
) -> list[Path]:
    llvm_ar = portlib.find_tool(None, "llvm-ar", args.llvm_bin)
    listing = subprocess.run(
        [llvm_ar, "t", str(archive)], text=True, capture_output=True
    )
    if listing.returncode != 0:
        raise PortError(f"cannot list archive {archive}:\n{listing.stderr.strip()}")
    verbose_listing = subprocess.run(
        [llvm_ar, "tv", str(archive)], text=True, capture_output=True
    )
    names = listing.stdout.splitlines()
    sizes: list[int] | None = []
    if verbose_listing.returncode == 0:
        for line in verbose_listing.stdout.splitlines():
            fields = line.split()
            try:
                sizes.append(int(fields[2]))
            except (IndexError, ValueError):
                sizes = None
                break
    else:
        sizes = None
    if sizes is not None and len(sizes) != len(names):
        sizes = None
    by_basename: dict[str, list[Path]] = {}
    for native_object in object_map:
        by_basename.setdefault(native_object.name, []).append(native_object)
    native_src = manifest.native_src
    result: list[Path] = []
    for index, raw in enumerate(names):
        member = Path(raw.strip()).name
        if not member.endswith(".o"):
            continue
        candidates = [
            archive.parent / member,
            archive.parent / ".libs" / member,
            native_src / member,
            *by_basename.get(member, []),
        ]
        unique_candidates: list[Path] = []
        for candidate in candidates:
            if candidate not in unique_candidates:
                unique_candidates.append(candidate)
        candidates = [
            candidate
            for candidate in unique_candidates
            if candidate.exists() and candidate in object_map
        ]
        native_object = None
        if sizes is not None:
            # Archive members store only basenames, so two translation units
            # with the same name are indistinguishable by name alone. Match
            # the recorded member size to keep the right object.
            sized = [
                candidate
                for candidate in candidates
                if candidate.stat().st_size == sizes[index]
            ]
            if len(sized) == 1:
                native_object = sized[0]
            elif sized:
                # Several build directories can contain the same source
                # compiled with different flags. If the bytes are identical,
                # any of them is a valid translation unit for the archive
                # member. Otherwise compare the actual member bytes.
                digests = {sha256_file(candidate) for candidate in sized}
                if len(digests) == 1:
                    native_object = sized[0]
                else:
                    extracted = subprocess.run(
                        [llvm_ar, "p", str(archive), member],
                        capture_output=True,
                    )
                    if extracted.returncode == 0:
                        member_digest = hashlib.sha256(extracted.stdout).hexdigest()
                        matching = [
                            candidate
                            for candidate in sized
                            if sha256_file(candidate) == member_digest
                        ]
                        if matching:
                            native_object = matching[0]
                if native_object is None:
                    options = ", ".join(
                        candidate.relative_to(native_src).as_posix()
                        for candidate in sized
                    )
                    raise PortError(
                        f"ambiguous archive member '{member}' in {archive}: {options}"
                    )
        if native_object is None:
            native_object = next(iter(candidates), None)
        if native_object is None:
            matches = by_basename.get(member, [])
            if sizes is not None:
                matches = [
                    path
                    for path in matches
                    if path.exists() and path.stat().st_size == sizes[index]
                ]
            if len(matches) == 1:
                native_object = matches[0]
            elif matches:
                options = ", ".join(
                    path.relative_to(native_src).as_posix() for path in matches
                )
                raise PortError(
                    f"ambiguous archive member '{member}' in {archive}: {options}"
                )
        if native_object is None:
            raise PortError(
                f"archive member '{member}' in {archive} has no C compile command"
            )
        result.append(native_object)
    return result


def project_archive(library: str, directories: list[Path]) -> Path | None:
    for directory in directories:
        candidate = directory / f"lib{library}.a"
        if candidate.exists():
            return candidate
    return None


def target_objects(
    manifest: Manifest,
    target: LinkCommand,
    object_map: dict[Path, Module],
    args: argparse.Namespace,
) -> list[Path]:
    native_src = manifest.native_src
    objects: set[Path] = set()
    directories = link_include_dirs(target.argv, target.cwd)
    for token in target.argv:
        candidate = abspath(Path(token), target.cwd)
        if candidate.suffix == ".o" and candidate in object_map:
            objects.add(candidate)
            continue
        path = resolve_link_token(target.cwd, token)
        if path is None:
            continue
        if path.suffix == ".la":
            path = resolve_la(path)
        if path is None:
            continue
        if path.suffix == ".o":
            if not is_under(path, native_src):
                continue
            if path not in object_map:
                raise PortError(
                    f"{target.rel_output}: object {path} has no C compile command"
                )
            objects.add(path)
            continue
        if path.suffix == ".a":
            if is_under(path, native_src):
                objects.update(archive_objects(manifest, path, object_map, args))
            continue
        if (path.suffix in (".so", ".dylib") or ".so" in path.name) and is_under(
            path, native_src
        ):
            raise PortError(
                f"{target.rel_output}: shared library {path} is unsupported; "
                "configure a static build"
            )
    for library in link_libraries(target.argv):
        archive = project_archive(library, directories)
        if archive is None or not is_under(archive, native_src):
            continue
        objects.update(archive_objects(manifest, archive, object_map, args))
    return sorted(objects)


def system_libraries(targets: list[LinkCommand], native_src: Path) -> list[str]:
    libraries: list[str] = []
    for target in targets:
        directories = link_include_dirs(target.argv, target.cwd)
        for library in link_libraries(target.argv):
            archive = project_archive(library, directories)
            if archive is not None and is_under(archive, native_src):
                # Project archives are expanded into objects, not linked by -l.
                continue
            if library not in libraries:
                libraries.append(library)
        if "-pthread" in target.argv and "pthread" not in libraries:
            libraries.append("pthread")
    return libraries


def find_main(
    objects: list[Path],
    object_map: dict[Path, Module],
    args: argparse.Namespace,
) -> Path:
    nm = portlib.find_tool(None, "llvm-nm", args.llvm_bin)
    symbol_candidates: list[Path] = []
    text_candidates: list[Path] = []
    for obj in objects:
        has_main = False
        nm_succeeded = False
        if obj.exists():
            result = subprocess.run(
                [nm, "-g", "--defined-only", str(obj)],
                text=True,
                capture_output=True,
            )
            if result.returncode != 0:
                fallback = shutil.which("nm")
                if fallback:
                    result = subprocess.run(
                        [fallback, "-g", "--defined-only", str(obj)],
                        text=True,
                        capture_output=True,
                    )
            if result.returncode == 0:
                nm_succeeded = True
                for line in result.stdout.splitlines():
                    parts = line.split()
                    if (
                        len(parts) >= 3
                        and parts[-1] == "main"
                        and parts[-2] in ("T", "t")
                    ):
                        has_main = True
                        break
        if has_main:
            symbol_candidates.append(obj)
            continue
        if nm_succeeded:
            continue
        module = object_map.get(obj)
        if module is None:
            continue
        try:
            source = module.source.read_text(errors="replace")
        except OSError:
            source = ""
        # Only a definition at the start of a line; strings and comments that
        # merely mention "main(" must not select the entry module.
        if re.search(r"^[ \t]*(?:int|void)[ \t]+main[ \t]*\(", source, re.MULTILINE):
            text_candidates.append(obj)
    candidates = symbol_candidates or text_candidates
    if not candidates:
        raise PortError("cannot find a C object defining 'main'")
    return candidates[0]


@dataclass
class ProjectTarget:
    name: str
    link: LinkCommand
    objects: list[Path]
    main_object: Path
    main_module: Module


def unique_bin_name(value: str, used: set[str]) -> str:
    base = re.sub(r"[^A-Za-z0-9_-]", "_", value).strip("_") or "bin"
    name = base
    suffix = 2
    while name in used:
        name = f"{base}_{suffix}"
        suffix += 1
    used.add(name)
    return name


def select_targets(manifest: Manifest, links: list[LinkCommand]) -> list[LinkCommand]:
    by_relative = {link.rel_output.as_posix(): link for link in links}
    requested = [target.removeprefix("./") for target in manifest.translate_targets]
    if not requested:
        return sorted(links, key=lambda link: link.rel_output.as_posix())
    selected = []
    for target in requested:
        link = by_relative.get(target)
        if link is None:
            available = ", ".join(sorted(by_relative)) or "none"
            raise PortError(f"target '{target}' was not linked; available: {available}")
        selected.append(link)
    return selected


def unique_module_stem(stem: str, used: set[str]) -> str:
    if stem not in used:
        return stem
    index = 1
    while True:
        suffix = "_port" if index == 1 else f"_port{index}"
        candidate = stem + suffix
        if candidate not in used:
            return candidate
        index += 1


def project_modules(
    manifest: Manifest,
    object_map: dict[Path, Module],
    targets: list[ProjectTarget],
) -> list[Module]:
    main_objects = {target.main_object for target in targets}
    modules: list[Module] = []
    non_main: set[Path] = set()
    for target in targets:
        for obj in target.objects:
            if obj in main_objects and obj != target.main_object:
                raise PortError(
                    f"{target.name}: main object {obj} is also needed by another target"
                )
            if obj != target.main_object:
                non_main.add(obj)

    # pllvm derives a module name from the file stem, so support module stems
    # must stay unique across the whole package.  Keep target names intact and
    # disambiguate support modules that collide with them or with each other.
    pll_root = manifest.build / "pll"
    used_stems = {target.name for target in targets}
    for obj in sorted(non_main):
        old = object_map[obj]
        relative = old.pll.relative_to(pll_root)
        stem = unique_module_stem(relative.stem, used_stems)
        used_stems.add(stem)
        if stem != relative.stem:
            relative = relative.with_name(stem + relative.suffix)
        parent = old.module_path.rpartition(".")[0]
        module_path = f"port.{parent}.{stem}" if parent else f"port.{stem}"
        modules.append(
            Module(
                source=old.source,
                rel_source=old.rel_source,
                module_path=module_path,
                pll=manifest.dir / "src" / "port" / relative,
                obj=old.obj,
                flags=old.flags,
                command=old.command,
            )
        )
    for target in targets:
        old = target.main_module
        modules.append(
            Module(
                source=old.source,
                rel_source=old.rel_source,
                module_path=target.name,
                pll=manifest.dir / "src" / f"{target.name}.pll",
                obj=old.obj,
                flags=old.flags,
                command=old.command,
            )
        )
    return modules


def write_pllvm_toml(
    manifest: Manifest,
    targets: list[ProjectTarget],
    libraries: list[str],
    link_args: list[str],
) -> None:
    lines = [
        "[package]",
        f"name = {toml_string(manifest.name)}",
        f"version = {toml_string(manifest.version or '0.0.0')}",
        "",
    ]
    for target in targets:
        lines.extend(
            [
                "[[bin]]",
                f"name = {toml_string(target.name)}",
                f"path = {toml_string('src/' + target.name + '.pll')}",
                "",
            ]
        )
    if libraries or link_args:
        lines.append("[build]")
        if libraries:
            lines.append(f"libs = {toml_list(libraries)}")
        if link_args:
            lines.append(f"link-args = {toml_list(link_args)}")
        lines.append("")
    lines.extend(["[profile.release]", "opt-level = 3", ""])
    (manifest.dir / "pllvm.toml").write_text("\n".join(lines))


def write_makefile(manifest: Manifest, args: argparse.Namespace) -> None:
    pllvm = args.pllvm
    if os.sep in pllvm:
        pllvm = os.path.relpath(Path(pllvm).resolve(), manifest.dir)
    (manifest.dir / "Makefile").write_text(
        "# Generated by tools/portc/portc.py.\n\n"
        f"PLLVM ?= {pllvm}\n\n"
        ".PHONY: all build clean\n\n"
        "all: build\n\n"
        "build:\n"
        "\t$(PLLVM) build --release\n\n"
        "clean:\n"
        "\t$(PLLVM) clean\n"
    )


def write_project_readme(manifest: Manifest, targets: list[ProjectTarget]) -> None:
    description = manifest.description or manifest.name
    if not description.endswith((".", "!", "?")):
        description += "."
    lines = [
        f"# {manifest.name} on pllvm",
        "",
        description,
        "",
        f"Upstream: {manifest.url}",
        "",
        "## Build",
        "",
        "```sh",
        "pllvm build --release",
        "```",
        "",
        "## Output",
        "",
    ]
    for target in targets:
        lines.append(f"- `build/release/{target.name}`")
    lines.extend(
        [
            "",
            "## Layout",
            "",
            "- `vendor/` is the unmodified upstream release.",
            "- `portc.toml` describes the upstream build and C-to-pllvm translation.",
            "- `pllvm.toml` and `src/` form a normal pllvm package.",
            "- `build/native-src/` and `build/commands.jsonl` are generation artifacts.",
            "",
        ]
    )
    (manifest.dir / "README.md").write_text("\n".join(lines))


def generate_project(manifest: Manifest, args: argparse.Namespace) -> list[str]:
    if not manifest.vendor.exists():
        fetch_project(manifest)
    else:
        print(f"vendor: {manifest.vendor}")
    ensure_native(manifest, args)
    compiles, links = parse_log(manifest)
    if not compiles:
        raise PortError(
            "no C compile commands recorded; check native.build and the "
            f"command log at {manifest.build / 'commands.jsonl'}"
        )
    _, object_map = plan_modules(manifest, compiles)
    selected = select_targets(manifest, links)
    if not selected:
        raise PortError("no executable targets found")

    targets: list[ProjectTarget] = []
    used_names: set[str] = set()
    for link in selected:
        objects = target_objects(manifest, link, object_map, args)
        if not objects:
            raise PortError(f"{link.rel_output}: no C objects found")
        main_object = find_main(objects, object_map, args)
        main_module = object_map.get(main_object)
        if main_module is None:
            raise PortError(
                f"{link.rel_output}: main object {main_object} has no C compile command"
            )
        name = unique_bin_name(link.rel_output.name, used_names)
        targets.append(
            ProjectTarget(
                name=name,
                link=link,
                objects=objects,
                main_object=main_object,
                main_module=main_module,
            )
        )

    libraries = system_libraries(selected, manifest.native_src)
    link_args = manifest.translate_link_args
    modules = project_modules(manifest, object_map, targets)
    source_root = manifest.dir / "src"
    if source_root.exists():
        shutil.rmtree(source_root)
    (manifest.dir / "build.py").unlink(missing_ok=True)
    generate_modules(manifest, modules, args)
    write_pllvm_toml(manifest, targets, libraries, link_args)
    write_makefile(manifest, args)
    write_project_readme(manifest, targets)
    print(f"\nproject: {len(targets)} bin(s), {len(modules)} module(s)")
    for target in targets:
        print(f"  {target.name}: src/{target.name}.pll")
    for library in libraries:
        print(f"  link library: -l{library}")
    return [target.name for target in targets]


def run_pllvm_build(manifest: Manifest, args: argparse.Namespace) -> None:
    pllvm = args.pllvm
    if os.sep in pllvm:
        pllvm = str(Path(pllvm).resolve())
    command = [pllvm, "build", "--release", "-j", str(args.jobs)]
    print(f"pllvm: {' '.join(command)}")
    result = subprocess.run(command, cwd=manifest.dir)
    if result.returncode != 0:
        raise PortError(f"pllvm build failed ({result.returncode})")


def clean_project(manifest: Manifest, args: argparse.Namespace) -> None:
    pllvm = args.pllvm
    if os.sep in pllvm:
        pllvm = str(Path(pllvm).resolve())
    if (manifest.dir / "pllvm.toml").exists():
        result = subprocess.run([pllvm, "clean"], cwd=manifest.dir)
        if result.returncode != 0:
            raise PortError(f"pllvm clean failed ({result.returncode})")
    else:
        shutil.rmtree(manifest.build, ignore_errors=True)
    print("clean: build removed")


def write_recipe(path: Path, values: dict) -> None:
    upstream = values["upstream"]
    native = values["native"]
    translate = values["translate"]
    lines = ["[upstream]", f"name = {toml_string(upstream['name'])}"]
    for key in (
        "version",
        "url",
        "sha256",
        "license",
        "license_file",
        "description",
    ):
        if upstream.get(key):
            lines.append(f"{key} = {toml_string(upstream[key])}")
    lines.extend(["", "[native]"])
    if native.get("configure"):
        lines.append(f"configure = {toml_list(native['configure'])}")
    lines.append(f"build = {toml_list(native['build'])}")
    if native.get("stamp"):
        lines.append(f"stamp = {toml_string(native['stamp'])}")
    if native.get("build_dir"):
        lines.append(f"build_dir = {toml_string(native['build_dir'])}")
    if native.get("cflags"):
        lines.append(f"cflags = {toml_string(native['cflags'])}")
    lines.extend(["", "[translate]"])
    if translate.get("targets"):
        lines.append(f"targets = {toml_list(translate['targets'])}")
    lines.append(f"opt_level = {toml_string(translate.get('opt_level', 'auto'))}")
    lines.append(f"cflags = {toml_list(translate.get('cflags', []))}")
    lines.append(f"strip = {toml_list(translate.get('strip', []))}")
    if translate.get("link_args"):
        lines.append(f"link_args = {toml_list(translate['link_args'])}")
    lines.append(f"macros = {toml_bool(translate.get('macros', True))}")
    lines.append(f"fields = {toml_bool(translate.get('fields', True))}")
    lines.append(f"comments = {toml_bool(translate.get('comments', True))}")
    lines.append("")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines))


def command_new(args: argparse.Namespace) -> None:
    project = Path(args.name)
    if not project.is_absolute() and len(project.parts) == 1:
        project = ROOT / project
    project = project.resolve()
    recipe = project / "portc.toml"
    if recipe.exists() and not args.force:
        raise PortError(f"{recipe} already exists; pass --force to replace")
    values = {
        "upstream": {
            "name": project.name,
            "version": args.version,
            "url": args.url,
            "sha256": args.sha256,
            "license": args.license,
            "license_file": args.license_file,
            "description": args.description,
        },
        "native": {
            "configure": args.configure,
            "build": args.build or ["make"],
            "stamp": args.stamp or ("Makefile" if args.configure else ""),
            "build_dir": args.build_dir,
            "cflags": args.cflags,
        },
        "translate": {
            "targets": args.target,
            "opt_level": args.opt_level,
            "cflags": [],
            "strip": [],
            "link_args": args.link_arg,
            "macros": not args.no_macros,
            "fields": not args.no_fields,
        },
    }
    write_recipe(recipe, values)
    print(f"recipe: {recipe}")
    manifest = Manifest(recipe)
    fetch_project(manifest, force=args.force)
    if args.force:
        args.rebuild_native = True
    generate_project(manifest, args)
    if not args.no_build:
        run_pllvm_build(manifest, args)


def command_generate(args: argparse.Namespace) -> None:
    manifest = Manifest(resolve_manifest(args.recipe))
    generate_project(manifest, args)


def command_build(args: argparse.Namespace) -> None:
    manifest = Manifest(resolve_manifest(args.recipe))
    if (
        args.regenerate
        or not (manifest.dir / "pllvm.toml").exists()
        or not (manifest.dir / "src").exists()
    ):
        generate_project(manifest, args)
    run_pllvm_build(manifest, args)


def command_fetch(args: argparse.Namespace) -> None:
    fetch_project(Manifest(resolve_manifest(args.recipe)), force=args.force)


def command_clean(args: argparse.Namespace) -> None:
    clean_project(Manifest(resolve_manifest(args.recipe)), args)


def common_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "--pllvm",
        default=str(REPO_ROOT / "build" / "dev" / "bin" / "pllvm"),
        help="pllvm executable",
    )
    parser.add_argument("--clang", help="clang executable")
    parser.add_argument("--cxx", help="clang++ executable")
    parser.add_argument(
        "--llvm-bin",
        default="/usr/lib/llvm-24/bin",
        help="directory with llvm-as, opt, llvm-ar, and llvm-nm",
    )
    parser.add_argument("--jobs", type=int, default=DEFAULT_JOBS, help="parallel jobs")
    parser.add_argument("-v", "--verbose", action="store_true")
    return parser


def main() -> int:
    common = common_parser()
    parser = argparse.ArgumentParser(
        description="Generate a normal pllvm project from a C upstream."
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    new = subparsers.add_parser(
        "new", parents=[common], help="fetch a project and generate its package"
    )
    new.add_argument("name", help="project directory under work/")
    new.add_argument("--url", required=True)
    new.add_argument("--sha256", default="")
    new.add_argument("--version", default="")
    new.add_argument("--license", default="")
    new.add_argument("--license-file", default="")
    new.add_argument("--description", default="")
    new.add_argument(
        "--configure",
        action="append",
        default=[],
        help="native configure command; may be repeated",
    )
    new.add_argument(
        "--build",
        action="append",
        default=[],
        help="native build command; may be repeated",
    )
    new.add_argument("--stamp", default="", help="configure stamp file")
    new.add_argument(
        "--build-dir",
        default="",
        help="native build directory, for CMake-style out-of-tree builds",
    )
    new.add_argument("--cflags", default="-O2 -g", help="native CFLAGS")
    new.add_argument(
        "--opt-level",
        default="auto",
        help="frontend IR optimization level, or auto for the native flags",
    )
    new.add_argument(
        "--target",
        action="append",
        default=[],
        help="native executable to port; default is all",
    )
    new.add_argument(
        "--link-arg",
        action="append",
        default=[],
        help="extra argument passed to the final linker; may be repeated",
    )
    new.add_argument(
        "--no-macros",
        action="store_true",
        help="do not map integer macros to named pllvm constants",
    )
    new.add_argument(
        "--no-fields",
        action="store_true",
        help="do not name C struct fields or rewrite GEP indices",
    )
    new.add_argument("--no-build", action="store_true")
    new.add_argument("--force", action="store_true")
    new.add_argument("--skip-native", action="store_true")
    new.add_argument("--rebuild-native", action="store_true")
    new.add_argument("--reconfigure", action="store_true")
    new.set_defaults(func=command_new)

    generate = subparsers.add_parser(
        "generate", parents=[common], help="regenerate the pllvm package"
    )
    generate.add_argument("recipe", help="portc.toml or project directory")
    generate.add_argument("--rebuild-native", action="store_true")
    generate.add_argument("--reconfigure", action="store_true")
    generate.add_argument("--skip-native", action="store_true")
    generate.set_defaults(func=command_generate)

    build = subparsers.add_parser(
        "build", parents=[common], help="build a generated pllvm package"
    )
    build.add_argument("recipe", help="portc.toml or project directory")
    build.add_argument("--regenerate", action="store_true")
    build.add_argument("--rebuild-native", action="store_true")
    build.add_argument("--reconfigure", action="store_true")
    build.add_argument("--skip-native", action="store_true")
    build.set_defaults(func=command_build)

    fetch = subparsers.add_parser(
        "fetch", parents=[common], help="download and unpack the vendor tree"
    )
    fetch.add_argument("recipe", help="portc.toml or project directory")
    fetch.add_argument("--force", action="store_true")
    fetch.set_defaults(func=command_fetch)

    clean = subparsers.add_parser(
        "clean", parents=[common], help="remove pllvm build artifacts"
    )
    clean.add_argument("recipe", help="portc.toml or project directory")
    clean.set_defaults(func=command_clean)

    args = parser.parse_args()
    try:
        args.func(args)
    except portlib.PortError as error:
        print(f"portc: error: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("portc: interrupted", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
