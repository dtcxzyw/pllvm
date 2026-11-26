"""Turn pure integer C macros into named pllvm constants.

clang expands macros before portc sees the LLVM IR, so a use of ``#define
FOO 42`` normally becomes a bare ``42`` operand. That loses the source-level
name and makes the generated module hard to maintain.

This module conservatively recovers object-like macros whose replacement list
is one integer literal. The clang JSON AST records both the spelling location
inside the macro definition and the expansion location at the use, so each
literal can be attributed to a specific macro. Only attributed operands are
rewritten; unrelated literals with the same value are left alone.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path

if __package__:
    from . import portast
else:
    import portast

_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_][A-Za-z0-9_]*)(.*)$")
_INTEGER = re.compile(
    r"^([+-]?)(0[xX][0-9A-Fa-f]+|0[bB][01]+|0[0-7]+|[1-9][0-9]*|0)([uUlL]*)$"
)
_TOKEN = re.compile(r"(?<![\w.@!#$%])[-+]?(?:0[xX][0-9A-Fa-f]+|[0-9]+)(?![\w.])")
_TYPED_TOKEN = re.compile(
    r"(?<![\w.@])i([0-9]+)\s+([-+]?(?:0[xX][0-9A-Fa-f]+|[0-9]+))(?![\w.])"
)
_C_TYPE_WIDTHS = {
    "bool": 1,
    "_Bool": 1,
    "char": 8,
    "signed char": 8,
    "unsigned char": 8,
    "short": 16,
    "short int": 16,
    "unsigned short": 16,
    "unsigned short int": 16,
    "int": 32,
    "unsigned int": 32,
    "long": 64,
    "long int": 64,
    "unsigned long": 64,
    "unsigned long int": 64,
    "long long": 64,
    "long long int": 64,
    "unsigned long long": 64,
    "unsigned long long int": 64,
    "__int128": 128,
    "unsigned __int128": 128,
}


@dataclass
class Macro:
    name: str
    value: int
    repl_start: int
    repl_end: int


@dataclass
class Use:
    macro: Macro
    value: int
    width: int | None
    line: int
    column: int
    declaration: str | None = None


def _strip_outer_parens(text: str) -> str:
    while text.startswith("(") and text.endswith(")"):
        depth = 0
        for index, char in enumerate(text):
            if char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0 and index != len(text) - 1:
                    return text
        text = text[1:-1].strip()
    return text


def _parse_integer(text: str) -> tuple[int, str] | None:
    body = _strip_outer_parens(text.strip())
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S).strip()
    body = re.sub(r"//.*", "", body).strip()
    match = _INTEGER.match(body)
    if not match:
        return None
    sign, digits, _suffix = match.groups()
    if digits.lower().startswith("0x"):
        value = int(digits, 16)
    elif digits.lower().startswith("0b"):
        value = int(digits, 2)
    elif len(digits) > 1 and digits.startswith("0"):
        value = int(digits, 8)
    else:
        value = int(digits, 10)
    if sign == "-":
        value = -value
    return value, match.group(0)


def _scan_definitions(source: bytes) -> list[Macro]:
    text = source.decode("latin-1")
    macros: list[Macro] = []
    offset = 0
    for line in text.splitlines(keepends=True):
        match = _DEFINE.match(line.rstrip("\r\n"))
        if match:
            name, rest = match.groups()
            if not rest.startswith("("):
                parsed = _parse_integer(rest)
                if parsed is not None:
                    value, spelling = parsed
                    needle = spelling
                    body_start = match.start(2)
                    index = line.find(needle, body_start)
                    if index >= 0:
                        macros.append(
                            Macro(
                                name=name,
                                value=value,
                                repl_start=offset + index,
                                repl_end=offset + index + len(needle),
                            )
                        )
        offset += len(line)
    return macros


def _location_offset(location) -> int | None:
    if not isinstance(location, dict):
        return None
    offset = location.get("offset")
    return offset if isinstance(offset, int) else None


def _type_width(qual_type: str) -> int | None:
    text = re.sub(r"\b(const|volatile|restrict|_Atomic)\b", "", qual_type)
    text = " ".join(text.split())
    return _C_TYPE_WIDTHS.get(text)


def _collect_uses(
    node, parent: str, declaration: str | None, macros: list[Macro], uses: list[Use]
) -> None:
    if not isinstance(node, dict):
        return
    kind = node.get("kind", "")
    if parent == "TranslationUnitDecl" and kind == "VarDecl":
        declaration = node.get("name") or declaration
    if kind == "IntegerLiteral":
        node_range = node.get("range") or {}
        begin = node_range.get("begin") or {}
        spelling = _location_offset(begin.get("spellingLoc"))
        expansion = begin.get("expansionLoc") or {}
        expansion_offset = _location_offset(expansion)
        if spelling is not None and expansion_offset is not None:
            macro = next(
                (
                    candidate
                    for candidate in macros
                    if candidate.repl_start <= spelling < candidate.repl_end
                ),
                None,
            )
            if macro is not None and expansion_offset != spelling:
                line = expansion.get("line")
                column = expansion.get("col")
                qual_type = (node.get("type") or {}).get("qualType", "")
                if isinstance(line, int) and isinstance(column, int):
                    uses.append(
                        Use(
                            macro=macro,
                            value=macro.value,
                            width=_type_width(qual_type),
                            line=line,
                            column=column,
                            declaration=declaration,
                        )
                    )
    for child in node.get("inner", []):
        _collect_uses(child, kind, declaration, macros, uses)


def _array_uses(document: dict, source_text: bytes, macros: list[Macro]) -> list[Use]:
    text = source_text.decode("latin-1")
    uses: list[Use] = []

    def walk(node, parent: str) -> None:
        if not isinstance(node, dict):
            return
        kind = node.get("kind", "")
        if parent == "TranslationUnitDecl" and kind == "VarDecl":
            name = node.get("name")
            qual_type = (node.get("type") or {}).get("qualType", "")
            dimensions = {int(value) for value in re.findall(r"\[(\d+)\]", qual_type)}
            node_range = node.get("range") or {}
            begin = _location_offset(node_range.get("begin"))
            end = _location_offset(node_range.get("end"))
            if name and dimensions and begin is not None and end is not None:
                declaration = text[begin : end + 1]
                for macro in macros:
                    if macro.value not in dimensions:
                        continue
                    if re.search(rf"\b{re.escape(macro.name)}\b", declaration):
                        uses.append(
                            Use(
                                macro=macro,
                                value=macro.value,
                                width=32,
                                line=0,
                                column=0,
                                declaration=name,
                            )
                        )
        for child in node.get("inner", []):
            walk(child, kind)

    walk(document, "")
    return uses


def _collect_enum_uses(document: dict, source: bytes, uses: list[Use]) -> None:
    values: dict[str, int] = {}
    for node in portast.walk(document):
        if node.get("kind") != "EnumConstantDecl":
            continue
        name = node.get("name")
        if not name:
            continue
        value = None
        for child in portast.walk(node):
            if child.get("kind") == "ConstantExpr" and child.get("value") is not None:
                value = int(child["value"])
                break
        if value is None:
            for child in portast.walk(node):
                if (
                    child.get("kind") == "IntegerLiteral"
                    and child.get("value") is not None
                ):
                    value = int(child["value"])
                    break
        if value is not None:
            values[name] = value
    if not values:
        return
    for node in portast.walk(document):
        if node.get("kind") != "DeclRefExpr":
            continue
        reference = node.get("referencedDecl") or {}
        if reference.get("kind") != "EnumConstantDecl":
            continue
        name = reference.get("name")
        if name not in values:
            continue
        begin = (node.get("range") or {}).get("begin") or {}
        offset = _location_offset(begin)
        encoded = name.encode("latin-1")
        if offset is not None:
            if source[offset : offset + len(encoded)] != encoded:
                continue
            line = source.count(b"\n", 0, offset) + 1
            last_newline = source.rfind(b"\n", 0, offset)
            column = offset - last_newline
        else:
            line = begin.get("line")
            column = begin.get("col")
            if not isinstance(line, int) or not isinstance(column, int):
                continue
        qual_type = (node.get("type") or {}).get("qualType", "")
        uses.append(
            Use(
                macro=Macro(name=name, value=values[name], repl_start=0, repl_end=0),
                value=values[name],
                width=_type_width(qual_type) or 32,
                line=line,
                column=column,
            )
        )


def _deduplicate(uses: list[Use]) -> list[Use]:
    seen: set[tuple[str, int, int | None, int, int, str | None]] = set()
    result: list[Use] = []
    for use in uses:
        key = (
            use.macro.name,
            use.value,
            use.width,
            use.line,
            use.column,
            use.declaration,
        )
        if key not in seen:
            seen.add(key)
            result.append(use)
    return result


def _parse_token(token: str) -> int | None:
    text = token.strip()
    sign = -1 if text.startswith("-") else 1
    text = text.lstrip("+-")
    try:
        if text.lower().startswith("0x"):
            value = int(text, 16)
        elif len(text) > 1 and text.startswith("0"):
            value = int(text, 8)
        else:
            value = int(text, 10)
    except ValueError:
        return None
    return sign * value


def _matches(value: int, candidate: int, width: int | None) -> bool:
    if width is None or width <= 0:
        return value == candidate
    if width == 1:
        return candidate in (0, 1) and value == candidate
    mask = (1 << width) - 1
    return (value & mask) == (candidate & mask)


def _code_parts(line: str) -> list[str]:
    return re.split(r'("(?:\\.|[^"\\])*")', line)


def _line_tokens(line: str) -> list[tuple[int, int | None]]:
    tokens: list[tuple[int, int | None]] = []
    parts = _code_parts(line)
    for index in range(0, len(parts), 2):
        part = parts[index]
        typed_spans: list[tuple[int, int]] = []
        for match in _TYPED_TOKEN.finditer(part):
            value = _parse_token(match.group(2))
            if value is not None:
                tokens.append((value, int(match.group(1))))
                typed_spans.append(match.span())
        for match in _TOKEN.finditer(part):
            if any(start <= match.start() < end for start, end in typed_spans):
                continue
            if re.search(r"\balign\s*$", part[: match.start()]):
                continue
            value = _parse_token(match.group(0))
            if value is not None:
                tokens.append((value, _type_before(part, match.start())))
    return tokens


def _type_before(text: str, position: int) -> int | None:
    width = None
    for match in re.finditer(r"(?<![\w.%@$!#])i([0-9]+)\b", text[:position]):
        width = int(match.group(1))
    return width


def _constant_name(macro: str, width: int, used: set[str]) -> str:
    base = f"${macro}"
    if base not in used:
        name = base
    else:
        base = f"${macro}_{width}"
        name = base
    suffix = 1
    while name in used:
        suffix += 1
        name = f"{base}_{suffix}"
    used.add(name)
    return name


def _rewrite_constants(
    line: str,
    candidates: list[Use],
    names: dict[tuple[str, int], str],
    widths: dict[str, dict[int, int]],
    used_names: set[str],
    value_counts: list[tuple[int, int | None]] | None = None,
) -> str:
    if not candidates:
        return line
    names_for_value: dict[int, set[str]] = {}
    for candidate in candidates:
        names_for_value.setdefault(candidate.value, set()).add(candidate.macro.name)
    ambiguous = {value for value, names in names_for_value.items() if len(names) > 1}
    candidates = [
        candidate for candidate in candidates if candidate.value not in ambiguous
    ]
    if not candidates:
        return line
    if value_counts is None:
        value_counts = _line_tokens(line)
    candidate_counts: dict[int, int] = {}
    for candidate in candidates:
        candidate_counts[candidate.value] = candidate_counts.get(candidate.value, 0) + 1
    candidates = [
        candidate
        for candidate in candidates
        if sum(
            1
            for value, width in value_counts
            if _matches(
                value,
                candidate.value,
                width if width is not None else candidate.width,
            )
        )
        == candidate_counts[candidate.value]
    ]
    if not candidates:
        return line
    parts = _code_parts(line)
    for index in range(0, len(parts), 2):
        part = parts[index]

        def replace_typed(match: re.Match[str]) -> str:
            width = int(match.group(1))
            value = _parse_token(match.group(2))
            if value is None:
                return match.group(0)
            for candidate in candidates:
                if _matches(value, candidate.value, width):
                    key = (candidate.macro.name, width)
                    if key not in names:
                        names[key] = _constant_name(
                            candidate.macro.name, width, used_names
                        )
                        widths.setdefault(candidate.macro.name, {})[width] = (
                            candidate.value
                        )
                    return f"i{width} {names[key]}"
            return match.group(0)

        part = _TYPED_TOKEN.sub(replace_typed, part)

        def replace_bare(match: re.Match[str], part: str = part) -> str:
            token = match.group(0)
            value = _parse_token(token)
            if value is None:
                return token
            prefix = part[: match.start()]
            if re.search(r"\balign\s*$", prefix):
                return token
            if re.search(r"\bi[0-9]+\s+$", prefix):
                return token
            width = _type_before(part, match.start()) or (
                candidates[0].width if candidates else None
            )
            if width is None:
                return token
            for candidate in candidates:
                candidate_width = width or candidate.width
                if candidate_width is None:
                    continue
                if _matches(value, candidate.value, candidate_width):
                    key = (candidate.macro.name, candidate_width)
                    if key not in names:
                        names[key] = _constant_name(
                            candidate.macro.name,
                            candidate_width,
                            used_names,
                        )
                        widths.setdefault(candidate.macro.name, {})[candidate_width] = (
                            candidate.value
                        )
                    return names[key]
            return token

        parts[index] = _TOKEN.sub(replace_bare, part)
    return "".join(parts)


def _switch_starts(document: dict, uses: list[Use]) -> dict[int, list[Use]]:
    starts: dict[int, list[Use]] = {}

    def walk(node) -> None:
        if not isinstance(node, dict):
            return
        if node.get("kind") == "SwitchStmt":
            node_range = node.get("range") or {}
            begin = (node_range.get("begin") or {}).get("line")
            end = (node_range.get("end") or {}).get("line")
            if isinstance(begin, int) and isinstance(end, int):
                starts[begin] = [use for use in uses if begin <= use.line <= end]
        for child in node.get("inner", []):
            walk(child)

    walk(document)
    return starts


def _line_value_counts(
    ir_lines: list[str], source_lines: dict[int, int]
) -> dict[int, list[tuple[int, int | None]]]:
    counts: dict[int, list[tuple[int, int | None]]] = {}
    current: int | None = None
    for index, line in enumerate(ir_lines):
        if index in source_lines:
            current = source_lines[index]
        elif not (current is not None and line.startswith("  ") and "=" not in line):
            continue
        if current is None:
            continue
        counts.setdefault(current, []).extend(_line_tokens(line))
    return counts


def _source_line_map(ir_lines: list[str]) -> dict[int, int]:
    locations: dict[int, int] = {}
    for line in ir_lines:
        match = re.match(r"^!(\d+)\s*=\s*!DILocation\(line:\s*(\d+)", line)
        if match:
            locations[int(match.group(1))] = int(match.group(2))
    source_lines: dict[int, int] = {}
    for index, line in enumerate(ir_lines):
        match = re.search(r"!dbg\s*!(\d+)", line)
        if match and int(match.group(1)) in locations:
            source_lines[index] = locations[int(match.group(1))]
    return source_lines


def rewrite(
    ir_text: str,
    *,
    source: Path,
    cflags: list[str],
    clang: str,
    cwd: Path,
    document: dict | None = None,
) -> str:
    """Rewrite attributable macro literals as pllvm constants."""
    text = source.read_bytes()
    macros = _scan_definitions(text)
    if document is None:
        document, _layout = portast.load(
            source=source, cflags=cflags, clang=clang, cwd=cwd
        )
    uses: list[Use] = []
    _collect_uses(document, "", None, macros, uses)
    uses.extend(_array_uses(document, text, macros))
    _collect_enum_uses(document, text, uses)
    uses = _deduplicate(uses)
    if not uses:
        return ir_text

    by_line: dict[int, list[Use]] = {}
    by_declaration: dict[str, list[Use]] = {}
    for use in uses:
        by_line.setdefault(use.line, []).append(use)
        if use.declaration:
            by_declaration.setdefault(use.declaration, []).append(use)

    ir_lines = ir_text.splitlines()
    source_lines = _source_line_map(ir_lines)
    line_value_counts = _line_value_counts(ir_lines, source_lines)
    switch_starts = _switch_starts(document, uses)
    names: dict[tuple[str, int], str] = {}
    widths: dict[str, dict[int, int]] = {}
    used_names: set[str] = set()
    output: list[str] = []
    current_source_line: int | None = None
    switch_candidates: list[Use] = []
    in_switch = False
    for index, line in enumerate(ir_lines):
        candidates: list[Use] = []
        source_line = source_lines.get(index)
        if source_line is not None:
            current_source_line = source_line
            candidates = by_line.get(source_line, [])
        elif (
            current_source_line is not None
            and line.startswith("  ")
            and "=" not in line
        ):
            # switch cases and phi incoming values continue an instruction
            # whose debug location belongs to the preceding line.
            candidates = by_line.get(current_source_line, [])
        if re.search(r"\bswitch\b", line):
            switch_line = (
                source_line if source_line is not None else current_source_line
            )
            switch_candidates = switch_starts.get(switch_line, [])
            in_switch = True
        if in_switch:
            candidates = switch_candidates
        global_match = re.match(r"^@([A-Za-z0-9_.$]+)\s*=", line)
        if global_match:
            candidates = by_declaration.get(global_match.group(1), candidates)
        counts = line_value_counts.get(
            current_source_line if in_switch else source_line
        )
        output.append(
            _rewrite_constants(line, candidates, names, widths, used_names, counts)
        )
        if in_switch and "]" in line:
            in_switch = False
            switch_candidates = []

    if not names:
        return ir_text
    prefix: list[str] = []
    for macro_name, by_width in widths.items():
        if len(by_width) == 1:
            width, value = next(iter(by_width.items()))
            prefix.append(f"const {names[(macro_name, width)]} = i{width} {value}")
        else:
            meta = f"@__pllvm_port_macro_{macro_name}"
            value = next(iter(by_width.values()))
            prefix.extend(
                [
                    f"meta define i128 {meta}() {{",
                    "entry:",
                    f"  ret i128 {value}",
                    "}",
                    "",
                ]
            )
            for width in sorted(by_width):
                prefix.append(f"const {names[(macro_name, width)]} = i{width} {meta}()")
    prefix.append("")
    return "\n".join([*prefix, *output]) + "\n"
