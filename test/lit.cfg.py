import os

import lit.formats
import lit.util

config.name = "pllvm"
config.test_format = lit.formats.ShTest(not lit.util.usePlatformSdkOnDarwin)
config.suffixes = [".test", ".pll"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.pllvm_obj_root, "test")
config.substitutions.append(("%pllvm", config.pllvm_tool))
config.substitutions.append(("%clang", config.pllvm_clang))
config.substitutions.append(("%FileCheck", config.pllvm_filecheck))
config.substitutions.append(("%target_triple", config.pllvm_target_triple))
if config.pllvm_not:
    config.substitutions.append(("%not", config.pllvm_not))
