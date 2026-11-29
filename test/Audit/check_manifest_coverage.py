#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check that the surface manifest covers every implemented LLVM 24 item."""

import argparse
import json
import re
import sys
from pathlib import Path

CONSTANT_ONLY = {"DsoLocalEquivalent", "NoCFI", "PtrAuth"}


def fail(message):
    print(message, file=sys.stderr)
    return 1


def parse_enum(text, name):
    match = re.search(
        r"enum\s+class\s+" + re.escape(name) + r"\b[^{]*\{(.*?)\};", text, re.S
    )
    if not match:
        return None
    body = re.sub(r"//[^\n]*", "", match.group(1))
    return re.findall(r"\b([A-Z][A-Za-z0-9_]*)\b", body)


def check_names(label, actual, expected):
    missing = expected - actual
    extra = actual - expected
    if missing:
        return f"{label}: missing {', '.join(sorted(missing))}"
    if extra:
        return f"{label}: unlisted {', '.join(sorted(extra))}"
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--semir", required=True)
    parser.add_argument("--semir-header", required=True)
    parser.add_argument("--attributes", required=True)
    parser.add_argument("--coverage", required=True)
    options = parser.parse_args()

    rows = json.loads(Path(options.manifest).read_text())
    seen = set()
    for row in rows:
        key = (row["kind"], row["name"])
        if key in seen:
            return fail(f"duplicate manifest row {key}")
        seen.add(key)
        if "error" not in row and "expect" not in row:
            return fail(f"row {key} has neither expect nor error")

    instructions = {name for kind, name in seen if kind == "instruction"}
    semir = Path(options.semir).read_text()
    opcodes = re.findall(r"PLLVM_OPCODE\((\w+)\)", semir)
    missing_instructions = []
    for opcode in opcodes:
        if opcode == "NAME" or opcode in CONSTANT_ONLY:
            continue
        spelling = "va_arg" if opcode == "VAArg" else opcode.lower()
        if spelling not in instructions:
            missing_instructions.append(opcode)
    if missing_instructions:
        return fail(
            "missing instruction rows: " + ", ".join(sorted(missing_instructions))
        )

    attributes = {name for kind, name in seen if kind == "attribute"}
    expected_attributes = set(Path(options.attributes).read_text().splitlines())
    missing_attributes = expected_attributes - attributes
    if missing_attributes:
        return fail("missing attribute rows: " + ", ".join(sorted(missing_attributes)))

    coverage = json.loads(Path(options.coverage).read_text())
    semir_header = Path(options.semir_header).read_text()
    for enum_name, expected in coverage["semirKinds"].items():
        actual = parse_enum(semir_header, enum_name)
        if actual is None:
            return fail(f"cannot find enum {enum_name} in {options.semir_header}")
        failure = check_names(f"{enum_name} inventory", set(actual), set(expected))
        if failure:
            return fail(failure)

    instruction_forms = coverage.get("instructionForms")
    if instruction_forms:
        manifest_names = {name for kind, name in seen if kind == "instruction"}
        missing = set(instruction_forms) - manifest_names
        if missing:
            return fail("missing instruction form rows: " + ", ".join(sorted(missing)))

    instruction_form_groups = coverage.get("instructionFormGroups")
    if instruction_form_groups:
        instruction_names = {name for kind, name in seen if kind == "instruction"}
        metadata_names = {name for kind, name in seen if kind == "metadata"}
        for group, names in instruction_form_groups.items():
            if not names:
                return fail(f"instruction form group {group} is empty")
            for name in names:
                if name not in instruction_names and name not in metadata_names:
                    return fail(
                        f"instruction form group {group} names unknown "
                        f"manifest row {name}"
                    )

    forms = coverage["forms"]
    for category in ("type", "constant", "metadata", "module"):
        if category not in forms:
            return fail(f"coverage inventory has no {category} forms")
        manifest_names = {name for kind, name in seen if kind == category}
        failure = check_names(
            f"{category} manifest", manifest_names, set(forms[category])
        )
        if failure:
            return fail(failure)

    module_forms = set(forms["module"])
    module_groups = coverage["moduleFormGroups"]
    covered_module = set()
    for group, names in module_groups.items():
        if not names:
            return fail(f"module form group {group} is empty")
        for name in names:
            if name not in module_forms:
                return fail(f"module group {group} names unknown form {name}")
            covered_module.add(name)
    failure = check_names("module form groups", covered_module, module_forms)
    if failure:
        return fail(failure)

    for enum_name, mapping in coverage["kindForms"].items():
        expected = set(coverage["semirKinds"][enum_name])
        keys = set(mapping)
        failure = check_names(f"{enum_name} form mapping", keys, expected)
        if failure:
            return fail(failure)
        category = {
            "TypeKind": "type",
            "ConstantKind": "constant",
            "MetadataKind": "metadata",
        }[enum_name]
        covered = set()
        for kind, names in mapping.items():
            if not names:
                return fail(f"{enum_name}.{kind} has no manifest form")
            for name in names:
                if name not in forms[category]:
                    return fail(f"{enum_name}.{kind} names unknown form {name}")
                if name not in {
                    manifest_name
                    for manifest_kind, manifest_name in seen
                    if manifest_kind == category
                }:
                    return fail(f"{enum_name}.{kind} form {name} missing from manifest")
                covered.add(name)
        failure = check_names(
            f"{enum_name} kind coverage", covered, set(forms[category])
        )
        if failure:
            return fail(failure)

    kinds = {}
    for kind, _ in seen:
        kinds[kind] = kinds.get(kind, 0) + 1
    print(
        "manifest coverage ok: "
        + ", ".join(f"{kind}={count}" for kind, count in sorted(kinds.items()))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
