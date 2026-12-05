from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [ROOT / "lib" / name for name in ("Sema", "Parse", "Meta")]
REFERENCE = ROOT / "docs" / "language" / "meta-reference.md"

PLACEHOLDERS = {"attribute_"}


def test_every_meta_interface_is_in_the_reference() -> None:
    names = set()
    for source in SOURCES:
        for path in source.rglob("*"):
            if path.suffix not in {".cpp", ".h"}:
                continue
            text = path.read_text(encoding="utf-8")
            names.update(re.findall(r'"@pllvm\.([A-Za-z0-9_.]+)"', text))
            names.update(re.findall(r'"pllvm\.([A-Za-z0-9_.]+)"', text))
    names = {name.removeprefix("meta.") for name in names}
    names.difference_update(PLACEHOLDERS)

    reference = REFERENCE.read_text(encoding="utf-8")
    missing = sorted(
        name
        for name in names
        if f"@pllvm.{name}" not in reference and f"@pllvm.meta.{name}" not in reference
    )

    assert not missing, (
        "meta interfaces missing from docs/language/meta-reference.md: "
        + ", ".join(missing)
    )


def test_reference_tables_are_well_formed() -> None:
    blocks = []
    current = []
    for line in REFERENCE.read_text(encoding="utf-8").splitlines():
        if line.startswith("|"):
            current.append(line)
        elif current:
            blocks.append(current)
            current = []
    if current:
        blocks.append(current)

    for block in blocks:
        columns = {line.count("|") for line in block}
        assert len(columns) == 1, f"inconsistent table columns: {block[0]}"
        for line in block:
            for span in line.split("`")[1::2]:
                assert "|" not in span, f"unescaped pipe in code span: {span}"
