from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest
from tools.portc import portast, portfields


def _clang() -> str:
    clang = shutil.which("clang")
    if not clang:
        pytest.skip("clang is not available")
    return clang


def _compile(tmp_path: Path, source: str) -> Path:
    c_file = tmp_path / "sample.c"
    c_file.write_text(source)
    ir_file = tmp_path / "sample.ll"
    subprocess.run(
        [
            _clang(),
            "-O2",
            "-Xclang",
            "-disable-llvm-passes",
            "-gline-tables-only",
            "-S",
            "-emit-llvm",
            str(c_file),
            "-o",
            str(ir_file),
        ],
        check=True,
        capture_output=True,
    )
    return ir_file


def _rewrite(tmp_path: Path, ir: str) -> str:
    source = tmp_path / "sample.c"
    document, layout = portast.load(
        source=source,
        cflags=["-O2", "-gline-tables-only"],
        clang=_clang(),
        cwd=tmp_path,
    )
    return portfields.rewrite(
        ir,
        source=source,
        cflags=["-O2", "-gline-tables-only"],
        clang=_clang(),
        cwd=tmp_path,
        document=document,
        layout_text=layout,
    )


def test_names_struct_fields(tmp_path):
    ir = _compile(
        tmp_path,
        """\
struct Inner { int x; long y; };
struct Outer { int tag; struct Inner inner; long value; };
struct Outer global_outer;
long read_inner(struct Outer *p) { return p->inner.y; }
""",
    ).read_text()

    out = _rewrite(tmp_path, ir)

    assert "%struct.Outer = type { i32 tag, %struct.Inner inner, i64 value }" in out
    assert "%struct.Inner = type { i32 x, i64 y }" in out


def test_rewrites_typed_gep_indices(tmp_path):
    (tmp_path / "sample.c").write_text(
        """\
struct Inner { int x; long y; };
struct Outer { int tag; struct Inner inner; long value; };
long read_inner(struct Outer *p) { return p->inner.y; }
"""
    )
    ir = """\
%struct.Inner = type { i32, i64 }
%struct.Outer = type { i32, %struct.Inner, i64 }

define i64 @read_inner(ptr %p) {
entry:
  %y = getelementptr inbounds %struct.Outer, ptr %p, i32 0, i32 1, i32 1
  %v = load i64, ptr %y, align 8
  ret i64 %v
}
"""

    out = _rewrite(tmp_path, ir)

    assert (
        "getelementptr inbounds %struct.Outer, ptr %p, i32 0, i32 .inner, i32 .y" in out
    )


def test_rewrites_global_byte_offset_gep_to_field_path(tmp_path):
    ir = _compile(
        tmp_path,
        """\
struct Inner { int x; long y; };
struct Outer { int tag; struct Inner inner; long value; };
struct Outer global_outer;
void write_value(void) { global_outer.inner.y = 7; }
""",
    ).read_text()

    out = _rewrite(tmp_path, ir)

    assert "getelementptr inbounds nuw (%struct.Outer, ptr @global_outer" in out
    assert "i32 .inner, i32 .y" in out
    assert "i8, ptr @global_outer" not in out


def test_leaves_union_fields_numeric(tmp_path):
    ir = _compile(
        tmp_path,
        """\
union U { int i; long l; };
union U global_u;
int read_i(void) { return global_u.i; }
""",
    ).read_text()

    out = _rewrite(tmp_path, ir)

    assert "%union.U = type { i64 }" in out
    assert "i32 .i" not in out
