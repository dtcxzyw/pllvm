"""Command-line package tool. Manifest edits use tomlkit."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import tomlkit

MANIFEST = "pllvm.toml"
LOCKFILE = "pllvm.lock"


def compiler() -> str:
    return os.environ.get("PLLVM_COMPILER", "pllvm")


def find_manifest(start: Path) -> Path:
    current = start.resolve()
    while True:
        candidate = current / MANIFEST
        if candidate.exists():
            return candidate
        if current.parent == current:
            raise SystemExit("pllvm: no pllvm.toml found")
        current = current.parent


def load_manifest(path: Path) -> tomlkit.TOMLDocument:
    return tomlkit.parse(path.read_text())


def save_manifest(path: Path, document: tomlkit.TOMLDocument) -> None:
    path.write_text(tomlkit.dumps(document))


def command_new(args: argparse.Namespace) -> int:
    root = Path(args.path)
    if root.exists() and any(root.iterdir()):
        raise SystemExit(f"pllvm: '{root}' already exists and is not empty")
    (root / "src").mkdir(parents=True, exist_ok=True)
    name = args.name or root.name
    is_lib = args.lib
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
        source_path.write_text(
            "define i32 @answer() {\n"
            "entry:\n"
            "  ret i32 42\n"
            "}\n"
        )
    else:
        source_path.write_text(
            "declare i32 @puts(ptr)\n"
            "\n"
            "@msg = constant [14 x i8] c\"hello, world\\00\"\n"
            "\n"
            "define i32 @main() {\n"
            "entry:\n"
            "  %p = getelementptr [14 x i8], ptr @msg, i64 0, i64 0\n"
            "  %r = call i32 @puts(ptr %p)\n"
            "  ret i32 0\n"
            "}\n"
        )
    print(f"created {root} ({'library' if is_lib else 'binary'} '{name}')")
    return 0


def load_lock_commits(root: Path) -> dict[str, str]:
    lock_path = root / LOCKFILE
    if not lock_path.exists():
        return {}
    document = tomlkit.parse(lock_path.read_text())
    commits: dict[str, str] = {}
    packages = document.get("package", [])
    if isinstance(packages, dict):
        packages = [packages]
    for entry in packages:
        if isinstance(entry, dict) and "name" in entry and "commit" in entry:
            commits[str(entry["name"])] = str(entry["commit"])
    return commits


def git_revision(url: str, reference: str | None) -> str:
    ref = reference or "HEAD"
    result = subprocess.run(
        ["git", "ls-remote", url, ref],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0 or not result.stdout.strip():
        raise SystemExit(f"pllvm: cannot resolve git revision '{ref}' of {url}")
    return result.stdout.splitlines()[0].split()[0]


def ensure_git_dependency(name: str, spec: dict, root: Path,
                          offline: bool) -> Path:
    target = root / "vendor" / name
    if (target / ".git").is_dir():
        return target
    if offline:
        raise SystemExit(
            f"pllvm: dependency '{name}' is not vendored and --offline is set"
        )
    url = str(spec["git"])
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        shutil.rmtree(target)
    subprocess.run(["git", "clone", url, str(target)], check=True)
    commits = load_lock_commits(root)
    reference = (
        commits.get(name)
        or spec.get("rev")
        or spec.get("tag")
        or spec.get("branch")
    )
    if reference:
        subprocess.run(
            ["git", "-C", str(target), "checkout", str(reference)], check=True
        )
    return target


def dependency_flags(document: tomlkit.TOMLDocument, root: Path,
                     profile: str) -> list[str]:
    flags: list[str] = []
    dependencies = document.get("dependencies", {})
    if not isinstance(dependencies, dict):
        return flags
    for name, spec in dependencies.items():
        if isinstance(spec, str):
            continue
        if isinstance(spec, dict) and "path" in spec:
            path = (root / str(spec["path"])).resolve()
            flags.extend(["--package", f"{name}={path}"])
            if (path / "src").is_dir():
                flags.extend(["-I", str(path / "src")])
            include = path / "build" / profile / "include"
            if include.is_dir():
                flags.extend(["-I", str(include)])
        elif isinstance(spec, dict) and "git" in spec:
            checkout = root / "vendor" / name
            if checkout.is_dir():
                flags.extend(["--package", f"{name}={checkout}"])
                flags.extend(["-I", str(checkout / "src")])
            else:
                raise SystemExit(
                    f"pllvm: dependency '{name}' is not fetched; run "
                    f"'pllvm fetch' or 'pllvm vendor'"
                )
    return flags


def command_build(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    package = document.get("package", {})
    package_name = str(package.get("name", root.name))
    profile = "release" if args.release else "dev"
    output_dir = root / "build" / profile
    output_dir.mkdir(parents=True, exist_ok=True)
    dependencies = document.get("dependencies", {})
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if isinstance(spec, dict) and "git" in spec:
                ensure_git_dependency(str(name), spec, root,
                                      bool(getattr(args, "offline", False)))
    flags = dependency_flags(document, root, profile)
    codegen = document.get("codegen", {})
    if isinstance(codegen, dict):
        if codegen.get("target-cpu"):
            flags.extend(["--target-cpu", str(codegen["target-cpu"])])
        if codegen.get("target-features"):
            features = codegen["target-features"]
            if isinstance(features, list):
                features = ",".join(str(feature) for feature in features)
            flags.extend(["--target-features", str(features)])
        if codegen.get("tune-cpu"):
            flags.extend(["--tune-cpu", str(codegen["tune-cpu"])])
    c_config = document.get("c", {})
    if isinstance(c_config, dict):
        for directory in c_config.get("include-dirs", []):
            flags.extend(["-I", str(directory)])
        for define in c_config.get("defines", []):
            flags.extend(["-D", str(define)])
    profile_table = document.get("profile", {})
    profile_config = {}
    if isinstance(profile_table, dict):
        selected = profile_table.get(profile, {})
        if isinstance(selected, dict):
            profile_config = selected
    opt_level = profile_config.get("opt-level")
    if opt_level is not None:
        flags.append(f"-O{opt_level}")
    elif args.release:
        flags.append("-O2")
    if profile_config.get("debug"):
        flags.append("-g")
    if profile_config.get("lto"):
        flags.extend(["--lto", str(profile_config["lto"])])
    if profile_config.get("strip"):
        flags.extend(["--strip", str(profile_config["strip"])])
    if profile_config.get("codegen-units"):
        flags.extend(["--codegen-units", str(profile_config["codegen-units"])])
    pgo_mode = profile_config.get("pgo")
    pgo_kind = str(profile_config.get("pgo-kind", "ir"))
    pgo_profile = profile_config.get("pgo-profile")
    if pgo_mode == "generate":
        flags.append("--pgo-generate")
        if pgo_kind in ("cs", "context", "context-sensitive"):
            flags.append("--pgo-context-sensitive")
    elif pgo_mode in ("use", "sample"):
        if pgo_profile is None:
            raise SystemExit(
                f"pllvm: profile '{profile}' enables PGO without pgo-profile"
            )
        if pgo_mode == "sample" or pgo_kind == "sample":
            flags.extend(["--pgo-sample", str(pgo_profile)])
        else:
            flags.extend(["--pgo-use", str(pgo_profile)])
    if args.target:
        flags.extend(["--target", args.target])
    build_script = root / "build.py"
    if build_script.exists():
        print(f"running build script {build_script}")
        environment = dict(os.environ)
        environment["PLLVM_OUT_DIR"] = str(output_dir)
        environment["PLLVM_PROFILE"] = profile
        environment["PLLVM_TARGET"] = args.target or ""
        result = subprocess.run([sys.executable, str(build_script)],
                                cwd=root, env=environment)
        if result.returncode != 0:
            return result.returncode
    targets: list[tuple[str, Path, bool]] = []
    lib = document.get("lib")
    if isinstance(lib, dict):
        targets.append((str(lib.get("name", package_name)),
                        root / str(lib["path"]), True))
    bins = document.get("bin", [])
    if isinstance(bins, dict):
        bins = [bins]
    for entry in bins:
        if isinstance(entry, dict):
            targets.append((str(entry.get("name", package_name)),
                            root / str(entry["path"]), False))
    if not targets:
        raise SystemExit("pllvm: manifest has no [[bin]] or [lib]")
    include_dir = output_dir / "include"
    include_dir.mkdir(parents=True, exist_ok=True)
    built: dict[str, Path] = {}
    headers: dict[str, Path] = {}
    for name, source, is_library in targets:
        if not source.exists():
            raise SystemExit(f"pllvm: source file '{source}' not found")
        before = {path: path.stat().st_mtime_ns
                  for path in include_dir.glob("*.h")}
        output = output_dir / name
        command = [
            compiler(), str(source), "--module-path", name,
            "-o", str(output), "--emit-header-dir", str(include_dir), *flags,
        ]
        if is_library:
            command.insert(2, "--emit-obj")
        print(" ".join(command))
        result = subprocess.run(command)
        if result.returncode != 0:
            return result.returncode
        built[name] = output
        expected = include_dir / f"{name}.h"
        if expected.exists():
            headers[name] = expected
        else:
            generated = [
                path for path in include_dir.glob("*.h")
                if before.get(path) != path.stat().st_mtime_ns
            ]
            if len(generated) != 1:
                raise SystemExit(
                    f"pllvm: cannot determine the generated header for '{name}'"
                )
            headers[name] = generated[0]
    if built:
        (output_dir / "build.json").write_text(
            json.dumps({"targets": {name: str(path) for name, path in built.items()},
                        "headers": {name: str(path) for name, path in headers.items()}},
                       indent=2)
        )
    return 0


def command_run(args: argparse.Namespace) -> int:
    build_args = argparse.Namespace(
        release=args.release, target=None, offline=args.offline
    )
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    if command_build(build_args) != 0:
        return 1
    package_name = str(document.get("package", {}).get("name", root.name))
    bins = document.get("bin", [])
    if isinstance(bins, dict):
        bins = [bins]
    name = args.bin or (str(bins[0].get("name", package_name)) if bins else package_name)
    binary = root / "build" / ("release" if args.release else "dev") / name
    if not binary.exists():
        raise SystemExit(f"pllvm: binary '{binary}' was not built")
    run_args = list(args.args)
    if run_args[:1] == ["--"]:
        run_args = run_args[1:]
    environment = os.environ.copy()
    profile_table = document.get("profile", {})
    if isinstance(profile_table, dict):
        selected = profile_table.get(
            "release" if args.release else "dev", {})
        if isinstance(selected, dict) and selected.get("pgo-output"):
            output = Path(str(selected["pgo-output"]))
            if not output.is_absolute():
                output = root / output
            environment.setdefault(
                "LLVM_PROFILE_FILE", str(output / "default-%p.profraw")
            )
    return subprocess.run([str(binary), *run_args],
                          env=environment).returncode


def command_add(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    dependencies = document.setdefault("dependencies", tomlkit.table())
    if args.path:
        dependencies[args.name] = {"path": args.path}
    elif args.git:
        table = tomlkit.inline_table()
        table["git"] = args.git
        if args.rev:
            table["rev"] = args.rev
        dependencies[args.name] = table
    else:
        dependencies[args.name] = args.version or "*"
    save_manifest(manifest_path, document)
    print(f"added dependency '{args.name}'")
    return 0


def command_remove(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    if args.name not in dependencies:
        raise SystemExit(f"pllvm: dependency '{args.name}' not found")
    del dependencies[args.name]
    save_manifest(manifest_path, document)
    print(f"removed dependency '{args.name}'")
    return 0


def command_tree(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    document = load_manifest(manifest_path)
    print(str(document.get("package", {}).get("name", manifest_path.parent.name)))
    dependencies = document.get("dependencies", {})
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            print(f"  {name} {spec}")
    return 0


def command_clean(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    build = manifest_path.parent / "build"
    if build.exists():
        shutil.rmtree(build)
    print("removed build directory")
    return 0


def command_vendor(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    vendor = root / "vendor"
    vendor.mkdir(exist_ok=True)
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if isinstance(spec, dict) and "path" in spec:
                source = (root / str(spec["path"])).resolve()
                target = vendor / name
                if target.exists():
                    shutil.rmtree(target)
                shutil.copytree(source, target)
                print(f"vendored {name} from {source}")
            elif isinstance(spec, dict) and "git" in spec:
                ensure_git_dependency(str(name), spec, root, False)
                print(f"vendored {name} from {spec['git']}")
    return command_lock(args)


def command_lock(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    old_commits = load_lock_commits(root)
    lock = tomlkit.document()
    packages = tomlkit.array()
    offline = bool(getattr(args, "offline", False))
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            entry = tomlkit.inline_table()
            entry["name"] = str(name)
            if isinstance(spec, dict) and "path" in spec:
                entry["path"] = str(spec["path"])
            elif isinstance(spec, dict) and "git" in spec:
                entry["git"] = str(spec["git"])
                for key in ("rev", "tag", "branch"):
                    if key in spec:
                        entry[key] = str(spec[key])
                commit = old_commits.get(str(name))
                if commit is None:
                    if offline:
                        raise SystemExit(
                            f"pllvm: no pinned commit for '{name}' in "
                            f"{LOCKFILE} and --offline is set"
                        )
                    commit = git_revision(
                        str(spec["git"]), spec.get("rev") or spec.get("tag")
                        or spec.get("branch")
                    )
                entry["commit"] = commit
            else:
                entry["version"] = str(spec)
            packages.append(entry)
    lock["version"] = 1
    lock["package"] = packages
    (root / LOCKFILE).write_text(tomlkit.dumps(lock))
    print(f"wrote {LOCKFILE}")
    return 0


def command_fetch(args: argparse.Namespace) -> int:
    manifest_path = find_manifest(Path.cwd())
    root = manifest_path.parent
    document = load_manifest(manifest_path)
    dependencies = document.get("dependencies", {})
    if isinstance(dependencies, dict):
        for name, spec in dependencies.items():
            if isinstance(spec, dict) and "git" in spec:
                ensure_git_dependency(str(name), spec, root, args.offline)
    if args.offline:
        print("offline: using vendored dependencies")
    return command_lock(args)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="pllvm")
    subcommands = parser.add_subparsers(dest="command", required=True)
    new = subcommands.add_parser("new", help="create a package")
    new.add_argument("path")
    new.add_argument("--name")
    new.add_argument("--lib", action="store_true")
    new.add_argument("--bin", action="store_true")
    new.set_defaults(func=command_new)
    build = subcommands.add_parser("build", help="build the current package")
    build.add_argument("--release", action="store_true")
    build.add_argument("--target")
    build.add_argument("--offline", action="store_true")
    build.set_defaults(func=command_build)
    run = subcommands.add_parser("run", help="build and run the package")
    run.add_argument("--release", action="store_true")
    run.add_argument("--bin")
    run.add_argument("--offline", action="store_true")
    run.add_argument("args", nargs=argparse.REMAINDER)
    run.set_defaults(func=command_run)
    add = subcommands.add_parser("add", help="add a dependency")
    add.add_argument("name")
    add.add_argument("version", nargs="?")
    add.add_argument("--path")
    add.add_argument("--git")
    add.add_argument("--rev")
    add.set_defaults(func=command_add)
    remove = subcommands.add_parser("remove", help="remove a dependency")
    remove.add_argument("name")
    remove.set_defaults(func=command_remove)
    tree = subcommands.add_parser("tree", help="print the dependency tree")
    tree.set_defaults(func=command_tree)
    clean = subcommands.add_parser("clean", help="remove build artifacts")
    clean.set_defaults(func=command_clean)
    vendor = subcommands.add_parser("vendor", help="vendor dependencies")
    vendor.set_defaults(func=command_vendor)
    fetch = subcommands.add_parser("fetch", help="fetch dependencies")
    fetch.add_argument("--offline", action="store_true")
    fetch.set_defaults(func=command_fetch)
    update = subcommands.add_parser("update", help="update the lockfile")
    update.add_argument("--offline", action="store_true")
    update.set_defaults(func=command_lock)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)
