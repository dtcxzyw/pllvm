#!/usr/bin/env python3
"""Shared normalisation and module generation for pllvm C ports.

The toolchain is deliberately small: clang produces LLVM IR, LLVM's own
assembler and instnamer make it deterministic, and pllvm validates the result.
Callers supply the compile flags because they come from the upstream build.
"""

from __future__ import annotations

import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

DROP_NAMED_METADATA = (
    "!llvm.ident",
    "!llvm.module.flags",
    "!llvm.errno.tbaa",
)

TARGET_STRING_ATTRIBUTES = (
    "min-legal-vector-width",
    "no-trapping-math",
    "stack-protector-buffer-size",
    "target-cpu",
    "target-features",
    "tune-cpu",
)


class PortError(RuntimeError):
    """A port step that cannot continue."""


def find_tool(explicit: str | None, name: str, llvm_bin: str | None) -> str:
    if explicit:
        return explicit
    if llvm_bin:
        candidate = Path(llvm_bin) / name
        if candidate.exists():
            return str(candidate)
    found = shutil.which(name)
    if found:
        return found
    for directory in ("/usr/lib/llvm-24/bin", "/usr/lib/llvm-23/bin"):
        candidate = Path(directory) / name
        if candidate.exists():
            return str(candidate)
    raise PortError(f"cannot find '{name}'; pass --llvm-bin")


def run(
    command: list[str],
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    check: bool = True,
) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        command,
        cwd=cwd,
        env=env,
        text=True,
        capture_output=True,
    )
    if check and result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        if detail:
            detail = "\n" + "\n".join(detail.splitlines()[-40:])
        raise PortError(
            f"command failed ({result.returncode}): {' '.join(command)}"
            f"\n  cwd: {cwd or Path.cwd()}{detail}"
        )
    return result


_STRING_LITERAL = re.compile(r'("(?:\\.|[^"\\])*")')


def split_quoted(line: str) -> list[str]:
    """Split a line into alternating code and string-literal parts."""
    return _STRING_LITERAL.split(line)


def location_offset(location) -> int | None:
    """Return a source byte offset from a clang JSON location, if present."""
    if not isinstance(location, dict):
        return None
    offset = location.get("offset")
    if isinstance(offset, int):
        return offset
    return None


def source_line_map(ir_lines: list[str]) -> dict[int, int]:
    """Map IR line indexes to source lines through !DILocation metadata."""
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


def strip_extension_hints(line: str) -> str:
    """Drop signext/zeroext while leaving string literals untouched.

    clang emits these as parameter/return hints for the native calling
    convention. pllvm asks clang's target ABI for the extension when building,
    so keeping the source target's hints would leak one target's choice into a
    portable module.
    """
    if line.lstrip().startswith(";"):
        return line
    parts = _STRING_LITERAL.split(line)
    changed = False
    for index in range(0, len(parts), 2):
        part = parts[index]
        stripped = re.sub(r"(?<!\w)(?:signext|zeroext)(?!\w)\s*", "", part)
        if stripped != part:
            changed = True
            part = stripped
        if changed:
            part = re.sub(r"[ \t]+([,\)\]\}])", r"\1", part)
        parts[index] = part
    return "".join(parts)


def normalize(ir: str) -> str:
    """Drop host-specific module state while preserving loop metadata."""
    lines: list[str] = []
    for line in ir.splitlines():
        line = strip_extension_hints(line)
        if line.startswith(
            (
                "; ModuleID",
                "source_filename",
                "target datalayout",
                "target triple",
            )
        ):
            continue
        if line.startswith(DROP_NAMED_METADATA):
            continue
        if line.startswith("; Function Attrs:"):
            continue
        lines.append(line)
    selective = ("target-cpu", "target-features", "tune-cpu")

    def attr_value(line: str, name: str) -> str | None:
        match = re.search(rf'"{re.escape(name)}"="([^"]*)"', line)
        return match.group(1) if match else None

    def baseline(values) -> str | None:
        present = [value for value in values if value is not None]
        if not present:
            return None
        counts = Counter(present)
        return max(counts, key=counts.get)

    groups = [line for line in lines if line.startswith("attributes #")]
    default_features = baseline(attr_value(line, "target-features") for line in groups)
    default_cpu = baseline(attr_value(line, "target-cpu") for line in groups)
    default_tune = baseline(attr_value(line, "tune-cpu") for line in groups)

    defaults = {
        "target-cpu": default_cpu,
        "target-features": default_features,
        "tune-cpu": default_tune,
    }
    for index, line in enumerate(lines):
        is_group = line.startswith("attributes #")
        for name in TARGET_STRING_ATTRIBUTES:
            if is_group and name in selective:
                value = attr_value(line, name)
                if value is None or value != defaults[name]:
                    continue
            line = re.sub(rf'\s*"{re.escape(name)}"="[^"]*"', "", line)
        lines[index] = line
    text = "\n".join(lines) + "\n"
    lines = []
    for line in text.splitlines():
        if line.startswith("attributes #"):
            line = re.sub(r"\{\s+", "{ ", line)
            line = re.sub(r"\s+\}", " }", line)
            line = re.sub(r"[ \t]{2,}", " ", line)
        lines.append(line)
    text = "\n".join(lines) + "\n"
    used = {
        number
        for line in text.splitlines()
        if not line.startswith("attributes #")
        for number in re.findall(r"#(\d+)", line)
    }
    lines = [
        line
        for line in text.splitlines()
        if not (
            line.startswith("attributes #")
            and re.match(r"attributes #(\d+)", line).group(1) not in used
        )
    ]
    return prune_metadata("\n".join(lines) + "\n")


def metadata_refs(line: str) -> list[int]:
    """Return the metadata numbers referenced outside string literals."""
    parts = re.split(r'("(?:\\.|[^"\\])*")', line)
    refs: list[int] = []
    for index in range(0, len(parts), 2):
        refs.extend(int(item) for item in re.findall(r"!(\d+)", parts[index]))
    return refs


def prune_metadata(text: str) -> str:
    """Drop metadata nodes that are no longer reachable from the IR."""
    lines = text.splitlines()
    definitions: dict[int, str] = {}
    roots: set[int] = set()
    for line in lines:
        match = re.match(r"^!(\d+)\s*=", line)
        if match:
            definitions[int(match.group(1))] = line
        else:
            roots.update(metadata_refs(line))
    reachable: set[int] = set()
    stack = list(roots)
    while stack:
        number = stack.pop()
        if number in reachable:
            continue
        reachable.add(number)
        definition = definitions.get(number)
        if definition is not None:
            stack.extend(metadata_refs(definition))
    kept = []
    for line in lines:
        match = re.match(r"^!(\d+)\s*=", line)
        if match and int(match.group(1)) not in reachable:
            continue
        kept.append(line)
    return "\n".join(kept) + "\n"


def source_digest(source: Path) -> str:
    return hashlib.sha256(source.read_bytes()).hexdigest()


def _llvm_string_length(literal: str) -> int:
    """Return the byte length of the text between the quotes of an IR string."""
    length = 0
    index = 0
    while index < len(literal):
        if literal[index] == "\\" and index + 1 < len(literal):
            if (
                index + 2 < len(literal)
                and literal[index + 1] in "0123456789abcdefABCDEF"
                and literal[index + 2] in "0123456789abcdefABCDEF"
            ):
                index += 3
            else:
                index += 2
        else:
            index += 1
        length += 1
    return length


def replace_file_builtin(ir: str, placeholder: str, display: str) -> str:
    """Replace a private placeholder string with the builtin @__FILE__."""
    pattern = re.compile(
        r"^(@[A-Za-z0-9_.$-]+) = private (?:unnamed_addr )?constant "
        r'\[\d+ x i8\] c"' + re.escape(placeholder) + r'\\00".*$',
        re.MULTILINE,
    )
    names = [match.group(1) for match in pattern.finditer(ir)]
    if names:
        ir = pattern.sub("", ir)
        for name in names:
            ir = re.sub(
                rf"(?<![\w.$-]){re.escape(name)}(?![\w.$-])",
                "@__FILE__",
                ir,
            )
    if placeholder in ir:
        # A use such as __FILE__ ":42" is folded into one string literal by
        # clang. Replace the text and fix the declared array size so the
        # initializer still matches its type.
        string_literal = re.compile(r'\[(\d+) x i8\] c"((?:[^"\\]|\\.)*)"')

        def replace_literal(match: re.Match[str]) -> str:
            literal = match.group(2)
            if placeholder not in literal:
                return match.group(0)
            literal = literal.replace(placeholder, display)
            return f'[{_llvm_string_length(literal)} x i8] c"{literal}"'

        ir = string_literal.sub(replace_literal, ir)
        ir = ir.replace(placeholder, display)
    return ir


def generate_module(
    *,
    source: Path,
    cwd: Path,
    cflags: list[str],
    module_path: str,
    pll_path: Path,
    header: str,
    clang: str,
    llvm_bin: str | None,
    pllvm: str,
    cache_dir: Path,
    passes: str = "sroa,instnamer",
    prefix_map: str | None = None,
    builtin_file: tuple[str, str] | None = None,
    comments: bool = True,
    macros: bool = True,
    fields: bool = True,
) -> int:
    """Compile one C file to a validated pllvm module.  Returns line count."""
    pll_path.parent.mkdir(parents=True, exist_ok=True)
    cache_dir.mkdir(parents=True, exist_ok=True)
    compile_flags = [*cflags]
    if comments or macros or fields:
        compile_flags.append("-gline-tables-only")
    with tempfile.TemporaryDirectory(prefix="portc-") as temporary:
        work = Path(temporary)
        ll = work / "module.ll"
        bc = work / "module.bc"
        named = work / "module.named.ll"
        checked = work / "module.out.ll"
        try:
            source_arg = str(source.relative_to(cwd))
        except ValueError:
            source_arg = str(source)
        mapped = [f"-fmacro-prefix-map={prefix_map}=."] if prefix_map else []
        run(
            [
                clang,
                "-S",
                "-emit-llvm",
                *compile_flags,
                *mapped,
                source_arg,
                "-o",
                str(ll),
            ],
            cwd=cwd,
        )
        llvm_as = find_tool(None, "llvm-as", llvm_bin)
        opt = find_tool(None, "opt", llvm_bin)
        run([llvm_as, str(ll), "-o", str(bc)])
        run([opt, "-S", f"-passes={passes}", str(bc), "-o", str(named)])
        raw = named.read_text()
        document = None
        layout_text = ""
        if macros or fields:
            try:
                if __package__:
                    from . import portast
                else:
                    import portast

                document, layout_text = portast.load(
                    source=source,
                    cflags=compile_flags,
                    clang=clang,
                    cwd=cwd,
                )
            except Exception as error:  # annotations are best effort
                print(
                    f"warning: source analysis skipped for {source}: {error}",
                    file=sys.stderr,
                )
        if comments or macros or fields:
            if __package__:
                from . import portcomments
            else:
                import portcomments
        if macros:
            if __package__:
                from . import portmacros
            else:
                import portmacros

            try:
                macro_text = portmacros.rewrite(
                    raw,
                    source=source,
                    cflags=compile_flags,
                    clang=clang,
                    cwd=cwd,
                    document=document,
                )
            except Exception as error:  # macros are best effort
                macro_text = raw
                print(
                    f"warning: macro constants skipped for {source}: {error}",
                    file=sys.stderr,
                )
        else:
            macro_text = raw
        if fields and document is not None:
            if __package__:
                from . import portfields
            else:
                import portfields

            try:
                field_text = portfields.rewrite(
                    macro_text,
                    source=source,
                    cflags=compile_flags,
                    clang=clang,
                    cwd=cwd,
                    document=document,
                    layout_text=layout_text,
                )
            except Exception as error:  # field names are best effort
                field_text = macro_text
                print(
                    f"warning: field names skipped for {source}: {error}",
                    file=sys.stderr,
                )
        else:
            field_text = macro_text

        def strip(candidate_text: str) -> str:
            if comments or macros or fields:
                return portcomments.strip_debug(candidate_text)
            return normalize(candidate_text)

        bases: list[str] = []
        for base in (field_text, macro_text, raw):
            if base not in bases:
                bases.append(base)
        candidates: list[str] = []
        for base in bases:
            plain = strip(base)
            if comments:
                try:
                    candidates.append(
                        portcomments.annotate(
                            base,
                            source=source,
                            cflags=compile_flags,
                            clang=clang,
                            cwd=cwd,
                            document=document,
                        )
                    )
                except Exception as error:  # comments are best effort
                    print(
                        f"warning: comments skipped for {source}: {error}",
                        file=sys.stderr,
                    )
            candidates.append(plain)

        def finish(candidate_body: str) -> str:
            if builtin_file:
                candidate_body = replace_file_builtin(candidate_body, *builtin_file)
            return header + "\n" + candidate_body

        candidate = work / pll_path.name
        command = [
            pllvm,
            "--emit-llvm-text",
            "--module-path",
            module_path,
            "--cache-dir",
            str(cache_dir),
            "--no-emit-header",
            str(candidate),
            "-o",
            str(checked),
        ]
        text = ""
        last_error: PortError | None = None
        for index, body in enumerate(candidates):
            text = finish(body)
            candidate.write_text(text)
            try:
                run(command)
                break
            except PortError as error:
                last_error = error
                if index + 1 < len(candidates):
                    print(
                        f"warning: generated module for {source} failed "
                        f"validation; retrying with a simpler variant: {error}",
                        file=sys.stderr,
                    )
        else:
            assert last_error is not None
            raise last_error
        pll_path.write_text(text)
    return len(text.splitlines())
