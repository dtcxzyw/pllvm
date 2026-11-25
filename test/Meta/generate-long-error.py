#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Print a macro whose body references a long, unknown meta function name."""

name = "a" * 600 + "tail"
print(
    "macro @m($body: code) -> code {\n"
    "entry:\n"
    f"  %x = call i64 @{name}()\n"
    "  quote { $body }\n"
    "}\n"
    "\n"
    "define i32 @main() {\n"
    "entry:\n"
    "  @m!({ ret i32 0 })\n"
    "}\n"
)
