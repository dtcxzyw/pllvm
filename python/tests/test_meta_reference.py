from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "lib" / "Sema"
REFERENCE = ROOT / "docs" / "language" / "meta-reference.md"

PLACEHOLDERS = {"meta.", "attribute_"}


def test_every_meta_interface_is_in_the_reference() -> None:
    names = set()
    for path in SOURCE.rglob("*"):
        if path.suffix not in {".cpp", ".h"}:
            continue
        names.update(
            re.findall(r'"@pllvm\.([A-Za-z0-9_.]+)"', path.read_text(encoding="utf-8"))
        )
    names.difference_update(PLACEHOLDERS)

    reference = REFERENCE.read_text(encoding="utf-8")
    missing = sorted(name for name in names if f"@pllvm.{name}" not in reference)

    assert not missing, (
        "meta interfaces missing from docs/language/meta-reference.md: "
        + ", ".join(missing)
    )
