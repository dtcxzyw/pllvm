"""Name C struct fields and use those names in generated GEPs.

clang emits positional GEP indices for C field accesses:

    getelementptr inbounds %struct.client, ptr %c, i32 0, i32 34

A later change to the header silently changes what ``34`` means. This module
recovers the field names from clang's AST, puts them in the ``%struct.*`` type
definitions, and rewrites the indices to pllvm's ``i32 .field`` form. clang's
record layout dump also lets it turn a global byte-offset GEP back into a typed
field path.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path

if __package__:
    from . import portast
else:
    import portast

_TYPE_DEF = re.compile(r"^(%[A-Za-z0-9_.$]+)\s*=\s*type\s+(.*)$")
_GLOBAL = re.compile(r"^@([A-Za-z0-9_.$]+)\s*=\s*.*?\b(?:global|constant)\s+([^\s,]+)")
_INDEX = re.compile(r"^(i[0-9]+)\s+([+-]?[0-9]+)$")
_FIELD_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
_LAYOUT_HEADER = re.compile(r"^\s*[0-9]+ \| (struct|union|class) ([A-Za-z0-9_.$]+)\s*$")
_LAYOUT_FIELD = re.compile(r"^\s*[0-9]+(?::[0-9]+-[0-9]+)? \|(\s+)(.*)$")
_LAYOUT_SIZE = re.compile(r"^\s*\| \[sizeof=([0-9]+), align=([0-9]+)\]")


@dataclass
class TypeInfo:
    kind: str
    fields: list[str] = field(default_factory=list)
    names: list[str | None] = field(default_factory=list)
    element: str | None = None
    target: str | None = None


@dataclass
class LayoutRecord:
    tag: str
    name: str
    offsets: list[int] = field(default_factory=list)
    texts: list[str] = field(default_factory=list)
    size: int = 0
    fields: list[tuple[str, int, str]] = field(default_factory=list)


def _split_top(text: str, separator: str = ",") -> list[str]:
    parts: list[str] = []
    start = 0
    depth = 0
    quote = False
    index = 0
    while index < len(text):
        char = text[index]
        if char == '"' and (index == 0 or text[index - 1] != "\\"):
            quote = not quote
        elif not quote:
            if char in "([{<":
                depth += 1
            elif char in ")]}>":
                depth = max(0, depth - 1)
            elif char == separator and depth == 0:
                parts.append(text[start:index].strip())
                start = index + 1
        index += 1
    parts.append(text[start:].strip())
    return parts


def _split_field_name(chunk: str) -> tuple[str, str | None]:
    depth = 0
    last_space = -1
    index = 0
    quote = False
    while index < len(chunk):
        char = chunk[index]
        if char == '"' and (index == 0 or chunk[index - 1] != "\\"):
            quote = not quote
        elif not quote:
            if char in "([{<":
                depth += 1
            elif char in ")]}>":
                depth = max(0, depth - 1)
            elif char == " " and depth == 0:
                last_space = index
        index += 1
    if last_space > 0:
        candidate = chunk[last_space + 1 :].strip()
        if _FIELD_NAME.match(candidate):
            return chunk[:last_space].strip(), candidate
    return chunk.strip(), None


def _type_info(text: str) -> TypeInfo:
    text = text.strip()
    if text == "opaque":
        return TypeInfo("opaque")
    if text.startswith("%"):
        return TypeInfo("alias", target=text)
    array = re.match(r"^\[([0-9]+) x (.*)\]$", text)
    if array:
        return TypeInfo("array", element=array.group(2).strip())
    packed = re.match(r"^<\{ (.*) \}>$", text)
    if packed:
        raw_fields = _split_top(packed.group(1))
    elif text.startswith("<") and text.endswith(">"):
        vector = re.match(r"^<([0-9]+) x (.*)>$", text)
        if vector:
            return TypeInfo("vector", element=vector.group(2).strip())
        raw_fields = []
    elif text.startswith("{") and text.endswith("}"):
        raw_fields = _split_top(text[1:-1])
    else:
        return TypeInfo("other")
    fields: list[str] = []
    names: list[str | None] = []
    for chunk in raw_fields:
        field_type, name = _split_field_name(chunk)
        fields.append(field_type)
        names.append(name)
    return TypeInfo("struct", fields=fields, names=names)


def _parse_types(ir_text: str) -> dict[str, TypeInfo]:
    types: dict[str, TypeInfo] = {}
    for line in ir_text.splitlines():
        match = _TYPE_DEF.match(line)
        if match:
            types[match.group(1)] = _type_info(match.group(2))
    return types


def _resolve(types: dict[str, TypeInfo], text: str) -> TypeInfo | None:
    seen: set[str] = set()
    current = text.strip()
    while True:
        info = types.get(current)
        if info is None:
            return _type_info(current)
        if info.kind != "alias":
            return info
        if current in seen or not info.target:
            return None
        seen.add(current)
        current = info.target


def _element_type(types: dict[str, TypeInfo], text: str, index: int) -> str | None:
    info = _resolve(types, text)
    if info is None:
        return None
    if info.kind == "struct":
        if 0 <= index < len(info.fields):
            return info.fields[index]
        return None
    if info.kind in ("array", "vector"):
        return info.element
    return None


def _field_name(types: dict[str, TypeInfo], text: str, index: int) -> str | None:
    info = _resolve(types, text)
    if info is None or info.kind != "struct":
        return None
    if 0 <= index < len(info.names):
        return info.names[index]
    return None


def _record_fields(document: dict) -> dict[tuple[str, str], list[str]]:
    records: dict[tuple[str, str], list[str]] = {}
    ambiguous: set[tuple[str, str]] = set()
    for node in portast.walk(document):
        if node.get("kind") != "RecordDecl":
            continue
        if not node.get("completeDefinition"):
            continue
        name = node.get("name") or ""
        tag = node.get("tagUsed") or "struct"
        if not name or tag not in ("struct", "union", "class"):
            continue
        fields = [
            child.get("name") or ""
            for child in node.get("inner", [])
            if child.get("kind") == "FieldDecl"
        ]
        key = (tag, name)
        if key in records and records[key] != fields:
            ambiguous.add(key)
        records[key] = fields
    for key in ambiguous:
        records.pop(key, None)
    return records


def _parse_layouts(layout_text: str) -> dict[tuple[str, str], LayoutRecord]:
    records: dict[tuple[str, str], LayoutRecord] = {}
    current: LayoutRecord | None = None
    bitfield = False
    for line in layout_text.splitlines():
        header = _LAYOUT_HEADER.match(line)
        if header:
            current = LayoutRecord(header.group(1), header.group(2))
            bitfield = False
            continue
        if current is None:
            continue
        size = _LAYOUT_SIZE.match(line)
        if size:
            current.size = int(size.group(1))
            if not bitfield:
                records[(current.tag, current.name)] = current
            current = None
            continue
        field = _LAYOUT_FIELD.match(line)
        if not field:
            continue
        spaces = len(field.group(1))
        if spaces != 3:
            continue
        if ":" in line.split("|", 1)[0]:
            bitfield = True
            continue
        offset = int(re.match(r"^\s*([0-9]+)", line).group(1))
        current.offsets.append(offset)
        current.texts.append(field.group(2).strip())
    return records


def _apply_type_names(
    ir_text: str,
    records: dict[tuple[str, str], list[str]],
) -> tuple[str, dict[str, TypeInfo]]:
    lines: list[str] = []
    for line in ir_text.splitlines():
        match = _TYPE_DEF.match(line)
        if not match:
            lines.append(line)
            continue
        name, body = match.groups()
        info = _type_info(body)
        record_key: tuple[str, str] | None = None
        for tag in ("struct", "union", "class"):
            prefix = "%" + tag + "."
            if name.startswith(prefix):
                record_key = (tag, name[len(prefix) :])
                break
        if record_key is None or record_key not in records:
            lines.append(line)
            continue
        field_names = records[record_key]
        if info.kind != "struct" or len(field_names) != len(info.fields):
            lines.append(line)
            continue
        named: list[str] = []
        for field_type, field_name in zip(info.fields, field_names, strict=True):
            if field_name:
                named.append(f"{field_type} {field_name}")
            else:
                named.append(field_type)
        if info.fields and body.lstrip().startswith("<{"):
            body_text = "<{ " + ", ".join(named) + " }>"
        else:
            body_text = "{ " + ", ".join(named) + " }"
        lines.append(f"{name} = type {body_text}")
    text = "\n".join(lines) + "\n"
    return text, _parse_types(text)


def _record_ref(qual_type: str) -> tuple[str, str] | None:
    if "*" in qual_type or "[" in qual_type:
        return None
    match = re.search(r"\b(struct|union|class)\s+([A-Za-z_][A-Za-z0-9_]*)", qual_type)
    if not match:
        return None
    return (match.group(1), match.group(2))


def _attach_layout_fields(
    layouts: dict[tuple[str, str], LayoutRecord],
    records: dict[tuple[str, str], list[str]],
    document: dict,
) -> None:
    types: dict[tuple[str, str], list[str]] = {}
    for node in portast.walk(document):
        if node.get("kind") != "RecordDecl" or not node.get("completeDefinition"):
            continue
        name = node.get("name") or ""
        tag = node.get("tagUsed") or "struct"
        if not name:
            continue
        fields = []
        for child in node.get("inner", []):
            if child.get("kind") != "FieldDecl":
                continue
            field_type = child.get("type") or {}
            qual = field_type.get("desugaredQualType") or field_type.get("qualType", "")
            fields.append(qual)
        types[(tag, name)] = fields
    for key, record in layouts.items():
        names = records.get(key)
        quals = types.get(key)
        if names is None or quals is None:
            continue
        if not (len(names) == len(record.offsets) == len(quals)):
            continue
        record.fields = [
            (field_name, offset, qual)
            for field_name, offset, qual in zip(
                names, record.offsets, quals, strict=True
            )
        ]


def _find_path(
    layouts: dict[tuple[str, str], LayoutRecord],
    tag: str,
    name: str,
    offset: int,
    depth: int = 0,
) -> list[tuple[int, str]] | None:
    if depth > 64:
        return None
    record = layouts.get((tag, name))
    if record is None:
        return None
    paths: list[list[tuple[int, str]]] = []
    for index, (field_name, field_offset, qual) in enumerate(record.fields):
        if field_offset == offset:
            paths.append([(index, field_name)])
            continue
        if field_offset > offset:
            continue
        nested = _record_ref(qual)
        if nested is None:
            continue
        sub = _find_path(
            layouts, nested[0], nested[1], offset - field_offset, depth + 1
        )
        if sub:
            paths.append([(index, field_name), *sub])
    if len(paths) == 1:
        return paths[0]
    return None


def _global_types(ir_text: str) -> dict[str, str]:
    types: dict[str, str] = {}
    for line in ir_text.splitlines():
        match = _GLOBAL.match(line)
        if match:
            types[match.group(1)] = match.group(2)
    return types


def _byte_gep(
    pointer: str,
    offset: str,
    globals_: dict[str, str],
    layouts: dict[tuple[str, str], LayoutRecord],
) -> tuple[str, list[str]] | None:
    match = re.match(r"^ptr\s+@([A-Za-z0-9_.$]+)$", pointer)
    if not match:
        return None
    global_type = globals_.get(match.group(1))
    if not global_type:
        return None
    index = _INDEX.match(offset)
    if not index:
        return None
    for tag in ("struct", "union", "class"):
        prefix = "%" + tag + "."
        if not global_type.startswith(prefix):
            continue
        path = _find_path(layouts, tag, global_type[len(prefix) :], int(index.group(2)))
        if not path:
            return None
        result = ["i32 0"]
        for _, field_name in path:
            if not field_name:
                return None
            result.append(f"i32 .{field_name}")
        return global_type, result
    return None


def _rewrite_args(
    args: list[str],
    types: dict[str, TypeInfo],
    globals_: dict[str, str],
    layouts: dict[tuple[str, str], LayoutRecord],
) -> list[str]:
    if len(args) < 3:
        return args
    source = args[0].strip()
    pointer = args[1].strip()
    raw_indices = args[2:]
    trailing: list[str] = []
    while raw_indices and raw_indices[-1].lstrip().startswith("!"):
        trailing.insert(0, raw_indices.pop())
    if source == "i8" and len(raw_indices) == 1:
        byte = _byte_gep(pointer, raw_indices[0], globals_, layouts)
        if byte:
            global_type, path = byte
            return [global_type, pointer, *path, *trailing]
    current = source
    for index_number, raw in enumerate(raw_indices):
        match = _INDEX.match(raw.strip())
        if not match:
            break
        width = match.group(1)
        value = int(match.group(2))
        if index_number > 0:
            field_name = _field_name(types, current, value)
            if field_name:
                raw_indices[index_number] = f"{width} .{field_name}"
        current = (
            current
            if index_number == 0
            else (_element_type(types, current, value) or "")
        )
    return [source, pointer, *raw_indices, *trailing]


def _gep_replace(
    text: str,
    start: int,
    types: dict[str, TypeInfo],
    globals_: dict[str, str],
    layouts: dict[tuple[str, str], LayoutRecord],
) -> tuple[str, int]:
    position = start + len("getelementptr")
    while True:
        match = re.match(r"\s*(inbounds|nuw|nusw)\b", text[position:])
        if match:
            position += match.end()
            continue
        inrange = re.match(r"\s*inrange\s*\(", text[position:])
        if not inrange:
            break
        open_paren = position + inrange.end() - 1
        depth = 1
        close = open_paren + 1
        while close < len(text) and depth:
            if text[close] == "(":
                depth += 1
            elif text[close] == ")":
                depth -= 1
            close += 1
        position = close
    arg_start = position
    while arg_start < len(text) and text[arg_start].isspace():
        arg_start += 1
    if arg_start < len(text) and text[arg_start] == "(":
        position = arg_start
        close = position + 1
        depth = 1
        while close < len(text) and depth:
            if text[close] == "(":
                depth += 1
            elif text[close] == ")":
                depth -= 1
            close += 1
        inner = text[position + 1 : close - 1]
        args = _split_top(inner)
        rewritten = _rewrite_args(args, types, globals_, layouts)
        segment = text[start : position + 1]
        if rewritten != args:
            segment += ", ".join(rewritten)
        else:
            segment += inner
        segment += ")"
        return segment, close
    rest = text[arg_start:]
    args = _split_top(rest)
    rewritten = _rewrite_args(args, types, globals_, layouts)
    segment = text[start:arg_start]
    segment += ", ".join(rewritten)
    return segment, len(text)


def _rewrite_geps(
    ir_text: str,
    types: dict[str, TypeInfo],
    globals_: dict[str, str],
    layouts: dict[tuple[str, str], LayoutRecord],
) -> str:
    lines: list[str] = []
    for line in ir_text.splitlines():
        output = ""
        position = 0
        while True:
            match = re.search(r"\bgetelementptr\b", line[position:])
            if not match:
                output += line[position:]
                break
            start = position + match.start()
            output += line[position:start]
            segment, position = _gep_replace(line, start, types, globals_, layouts)
            output += segment
            if position <= start:
                output += line[position:]
                break
        lines.append(output)
    return "\n".join(lines) + "\n"


def rewrite(
    ir_text: str,
    *,
    source: Path,
    cflags: list[str],
    clang: str,
    cwd: Path,
    document: dict | None = None,
    layout_text: str | None = None,
) -> str:
    """Add field names to struct types and rewrite GEP indices."""
    if document is None or layout_text is None:
        document, layout_text = portast.load(
            source=source, cflags=cflags, clang=clang, cwd=cwd
        )
    records = _record_fields(document)
    if not records:
        return ir_text
    layouts = _parse_layouts(layout_text)
    _attach_layout_fields(layouts, records, document)
    named_text, types = _apply_type_names(ir_text, records)
    globals_ = _global_types(ir_text)
    return _rewrite_geps(named_text, types, globals_, layouts)
