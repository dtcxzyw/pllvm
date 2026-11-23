import os
import sys

import lit.formats
import lit.util

config.name = "pllvm"
config.test_format = lit.formats.ShTest(not lit.util.usePlatformSdkOnDarwin)
config.suffixes = [".test", ".pll"]
config.excludes = ["Inputs"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.pllvm_obj_root, "test")
config.substitutions.append(("%pllvm", config.pllvm_tool))
config.substitutions.append(("%python", sys.executable))
config.substitutions.append(("%clang", config.pllvm_clang))
config.substitutions.append(("%FileCheck", config.pllvm_filecheck))
config.substitutions.append(("%target_triple", config.pllvm_target_triple))
if config.pllvm_not:
    config.substitutions.append(("%not", config.pllvm_not))
config.substitutions.append(("%llvm-dwarfdump", config.pllvm_dwarfdump))
config.substitutions.append(("%llvm-readobj", config.pllvm_readobj))
config.substitutions.append(("%llvm-profdata", config.pllvm_profdata))
if config.pllvm_previous_llvm_as and config.pllvm_previous_llvm_dis:
    config.available_features.add("previous-llvm")
    config.substitutions.append(("%llvm-as-prev", config.pllvm_previous_llvm_as))
    config.substitutions.append(
        ("%llvm-dis-prev", config.pllvm_previous_llvm_dis)
    )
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
