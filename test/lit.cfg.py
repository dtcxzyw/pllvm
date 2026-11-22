# SPDX-License-Identifier: Apache-2.0
import os

import lit.formats
import lit.util

config.name = "pllvm"
config.test_format = lit.formats.ShTest(not lit.util.usePlatformSdkOnDarwin)
config.suffixes = [".test"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.pllvm_obj_root, "test")
config.substitutions.append(("%pllvm", config.pllvm_tool))
