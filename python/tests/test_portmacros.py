from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

import pytest
from tools.portc import portmacros


def _clang() -> str:
    clang = shutil.which("clang")
    if not clang:
        pytest.skip("clang is not available")
    return clang


def _compile(tmp_path: Path, source: str) -> str:
    clang = _clang()
    c_file = tmp_path / "sample.c"
    c_file.write_text(source)
    ir_file = tmp_path / "sample.ll"
    subprocess.run(
        [
            clang,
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
    return ir_file.read_text()


def _rewrite(tmp_path: Path, clang: str, ir: str) -> str:
    return portmacros.rewrite(
        ir,
        source=tmp_path / "sample.c",
        cflags=["-O2", "-gline-tables-only"],
        clang=clang,
        cwd=tmp_path,
    )


def test_scan_definitions_accepts_only_pure_integer_macros():
    macros = portmacros._scan_definitions(
        b"""\
#define A 42
#define B 0xFFu
#define C (-7)
#define F(x) ((x) + 1)
#define D (A + 1)
"""
    )

    assert [(macro.name, macro.value) for macro in macros] == [
        ("A", 42),
        ("B", 255),
        ("C", -7),
    ]


def test_rewrite_maps_direct_uses_and_leaves_unrelated_literals(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
#define MAX 128
#define MASK 0xFFu
#define SIZE 4
#define ALIGN 4
int table[SIZE];
int limit = MAX;
int aligned = ALIGN;
int f(void) { return MAX; }
int g(void) { return 128; }
unsigned h(unsigned x) { return x & MASK; }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert "const $MAX = i32 128" in out
    assert "const $MASK = i32 255" in out
    assert "const $SIZE = i32 4" in out
    assert "@table = dso_local global [$SIZE x i32]" in out
    assert "@limit = dso_local global i32 $MAX" in out
    assert "@aligned = dso_local global i32 $ALIGN, align 4" in out
    assert "ret i32 $MAX" in out
    assert "ret i32 128" in out
    assert "and i32 %" in out and "$MASK" in out


def test_rewrite_does_not_guess_ambiguous_same_value_literals(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
#define A 42
int f(int x) { return x == A ? 42 : 0; }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert "$A" not in out
    assert out.count(" 42") == 2


def test_rewrite_uses_one_value_for_multiple_integer_types(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
#define FOO 42
int f(void) { return FOO; }
long g(void) { return FOO; }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert "meta define i128 @__pllvm_port_macro_FOO()" in out
    assert "const $FOO = i32 @__pllvm_port_macro_FOO()" in out
    assert "const $FOO_64 = i64 @__pllvm_port_macro_FOO()" in out
    assert "ret i32 $FOO" in out
    assert "ret i64 $FOO_64" in out


def test_rewrite_maps_enum_constant_uses(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
enum Color { RED = 1, GREEN = RED + 1 };
int f(void) { return GREEN; }
int g(void) { return 2; }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert "const $GREEN = i32 2" in out
    assert "ret i32 $GREEN" in out
    assert "ret i32 2" in out


def test_rewrite_distinguishes_redefined_macro_values(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
#define K 1
#define P(x) ((x) + K)
int f(int x) { return P(x); }
#undef K
#define K 2
int g(int x) { return P(x); }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert "const $K = i32 1" in out
    assert "const $K_2 = i32 2" in out
    f_body = out.split("define dso_local i32 @f")[1].split("}")[0]
    g_body = out.split("define dso_local i32 @g")[1].split("}")[0]
    assert re.search(r"\$K(?!_)", f_body)
    assert "$K_2" in g_body


def test_rewrite_does_not_rewrite_aggregate_indices(tmp_path):
    clang = _clang()
    ir = _compile(
        tmp_path,
        """\
enum Tag { TAG_ONE = 1 };
struct Pair { long a; long b; };
struct Pair make(long x) { return (struct Pair){ x, TAG_ONE }; }
long use(long x) { return make(x).b; }
""",
    )

    out = _rewrite(tmp_path, clang, ir)

    assert re.search(r"extractvalue \{ i64, i64 \} %[^,]+, 1\b", out)
    assert not re.search(r"extractvalue \{ i64, i64 \} %[^,]+, \$", out)
