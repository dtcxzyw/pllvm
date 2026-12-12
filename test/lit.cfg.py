import os
import platform
import sys

import lit.formats
import lit.util

config.name = "pllvm"
config.suffixes = [".test", ".pll"]
config.excludes = ["Inputs"]

# Driver golden tests inspect ELF objects for an x86-64 Linux host, and
# Execution tests link and run host executables with POSIX shell tooling.
# Keep those suites Linux-only until they grow per-platform expectations.
if sys.platform == "win32":
    config.available_features.add("system-windows")
    config.test_format = lit.formats.ShTest(execute_external=False)
    config.excludes.extend(["Driver", "Execution"])
elif sys.platform == "darwin":
    config.available_features.add("system-darwin")
    config.available_features.add("shell")
    config.test_format = lit.formats.ShTest(
        execute_external=True, force_execute_external=True
    )
    config.excludes.extend(["Driver", "Execution"])
else:
    config.available_features.add("system-linux")
    config.available_features.add("shell")
    config.test_format = lit.formats.ShTest(
        execute_external=True, force_execute_external=True
    )
machine = platform.machine().lower()
if machine in {"x86_64", "amd64", "i386", "i686"}:
    config.available_features.add("x86")
if machine in {"aarch64", "arm64"}:
    config.available_features.add("aarch64")
config.available_features.add(f"llvm-{config.pllvm_llvm_version_major}")
for target in config.pllvm_llvm_targets:
    config.available_features.add(f"target-{target.lower()}")
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.pllvm_obj_root, "test")
config.substitutions.append(("%llvm_major", config.pllvm_llvm_version_major))
config.substitutions.append(("%pllvm", config.pllvm_tool))
if config.pllvm_llubi_ext:
    config.available_features.add("llubi-ext")
    config.substitutions.append(("%llubi-ext", config.pllvm_llubi_ext))
config.substitutions.append(("%python", sys.executable))
if sys.platform == "win32":
    config.substitutions.extend(
        [
            ("%exe", ".exe"),
            ("%staticlib", ".lib"),
            ("%dylib", ".dll"),
            ("%importlib", ".dll.lib"),
            ("%rpath", ""),
        ]
    )
elif sys.platform == "darwin":
    config.substitutions.extend(
        [
            ("%exe", ""),
            ("%staticlib", ".a"),
            ("%dylib", ".dylib"),
            ("%rpath", "@loader_path"),
        ]
    )
else:
    config.substitutions.extend(
        [
            ("%exe", ""),
            ("%staticlib", ".a"),
            ("%dylib", ".so"),
            # The shell removes the backslash, so the linker sees $ORIGIN.
            ("%rpath", "\\$ORIGIN"),
        ]
    )
config.substitutions.append(("%clang", config.pllvm_clang))
config.substitutions.append(("%FileCheck", config.pllvm_filecheck))
config.substitutions.append(("%target_triple", config.pllvm_target_triple))
if config.pllvm_not:
    config.substitutions.append(("%not", config.pllvm_not))
config.substitutions.append(("%llvm-dwarfdump", config.pllvm_dwarfdump))
config.substitutions.append(("%llvm-readobj", config.pllvm_readobj))
config.substitutions.append(("%llvm-profdata", config.pllvm_profdata))
if config.pllvm_dwarfdump:
    config.available_features.add("llvm-dwarfdump")
if config.pllvm_readobj:
    config.available_features.add("llvm-readobj")
if config.pllvm_llvm_objdump:
    config.available_features.add("llvm-objdump")
    config.substitutions.append(("%llvm-objdump", config.pllvm_llvm_objdump))
if config.pllvm_dsymutil:
    config.available_features.add("dsymutil")
    config.substitutions.append(("%dsymutil", config.pllvm_dsymutil))
if config.pllvm_llvm_as and config.pllvm_llvm_dis:
    config.substitutions.append(("%llvm-as", config.pllvm_llvm_as))
    config.substitutions.append(("%llvm-dis", config.pllvm_llvm_dis))
if config.pllvm_qemu_aarch64 and os.path.isdir(config.pllvm_aarch64_sysroot):
    config.available_features.add("aarch64-qemu")
    config.substitutions.append(("%qemu-aarch64", config.pllvm_qemu_aarch64))
    config.substitutions.append(("%aarch64-sysroot", config.pllvm_aarch64_sysroot))
if config.pllvm_aarch64_gcc and os.path.exists(config.pllvm_aarch64_gcc):
    config.available_features.add("aarch64-link")
    config.substitutions.append(("%aarch64-gcc", config.pllvm_aarch64_gcc))
if config.pllvm_qemu_riscv64 and os.path.isdir(config.pllvm_riscv64_sysroot):
    config.available_features.add("riscv64-qemu")
    config.substitutions.append(("%qemu-riscv64", config.pllvm_qemu_riscv64))
    config.substitutions.append(("%riscv64-sysroot", config.pllvm_riscv64_sysroot))
if config.pllvm_riscv64_gcc and os.path.exists(config.pllvm_riscv64_gcc):
    config.available_features.add("riscv64-link")
    config.substitutions.append(("%riscv64-gcc", config.pllvm_riscv64_gcc))
