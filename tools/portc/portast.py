"""Load clang's JSON AST and record layouts for one translation unit.

The JSON AST gives declaration names and field lists; the record-layout dump
gives byte offsets. clang can emit both in one invocation, so portc splits the
output instead of running clang twice.
"""

from __future__ import annotations

import json
import threading
from pathlib import Path

if __package__:
    from . import portlib
else:
    import portlib

_DUMPS = threading.BoundedSemaphore(4)


def load(
    *,
    source: Path,
    cflags: list[str],
    clang: str,
    cwd: Path,
) -> tuple[dict, str]:
    """Return the AST document and the preceding record-layout dump."""
    try:
        source_arg = str(source.relative_to(cwd))
    except ValueError:
        source_arg = str(source)
    with _DUMPS:
        result = portlib.run(
            [
                clang,
                "-Xclang",
                "-ast-dump=json",
                "-Xclang",
                "-fdump-record-layouts-complete",
                "-fsyntax-only",
                *cflags,
                source_arg,
            ],
            cwd=cwd,
        )
    output = result.stdout
    marker = output.find("\n{\n")
    if marker < 0:
        return json.loads(output), ""
    return json.loads(output[marker + 1 :]), output[: marker + 1]


def walk(node):
    """Yield every dictionary node in an AST dump."""
    if isinstance(node, dict):
        yield node
        for child in node.get("inner", []):
            yield from walk(child)
