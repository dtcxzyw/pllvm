from __future__ import annotations

import hashlib
import json
import tomllib
import zipfile

import pytest
from tools.portc import portc, portcomments, portlib


def test_normalize_keeps_function_specific_target_features():
    ir = """\
define void @plain() #0 {
entry:
  ret void
}

define void @avx() #1 {
entry:
  ret void
}

attributes #0 = { "target-cpu"="x86-64" "target-features"="+sse2" }
attributes #1 = { "target-cpu"="x86-64" "target-features"="+sse2,+avx2" }
"""

    normalized = portlib.normalize(ir)

    assert '"target-features"="+sse2,+avx2"' in normalized
    assert '"target-features"="+sse2"' not in normalized
    assert '"target-cpu"="x86-64"' not in normalized


def test_fetch_unpacks_a_local_archive(tmp_path):
    archive = tmp_path / "source.zip"
    with zipfile.ZipFile(archive, "w") as bundle:
        bundle.writestr("pkg-1.0/README", "hello\n")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    recipe = tmp_path / "portc.toml"
    recipe.write_text(
        '[upstream]\nname = "pkg"\nversion = "1.0"\n'
        f'source = "{archive}"\nsha256 = "{digest}"\n'
    )

    portc.fetch_project(portc.Manifest(recipe))

    assert (tmp_path / "vendor" / "README").read_text() == "hello\n"
    assert "Source:" in (tmp_path / "vendor" / "PORTING.md").read_text()


def test_fetch_rejects_a_network_source(tmp_path):
    recipe = tmp_path / "portc.toml"
    recipe.write_text(
        '[upstream]\nname = "pkg"\nsource = "https://example.invalid/pkg.tar.gz"\n'
    )

    with pytest.raises(portc.PortError, match="not a local archive"):
        portc.fetch_project(portc.Manifest(recipe))


def test_fetch_with_missing_source_keeps_the_vendor_tree(tmp_path):
    recipe = tmp_path / "portc.toml"
    recipe.write_text('[upstream]\nname = "pkg"\nsource = "missing.tar.gz"\n')
    vendor = tmp_path / "vendor"
    vendor.mkdir()
    marker = vendor / "marker"
    marker.write_text("keep\n")

    with pytest.raises(portc.PortError, match="not a local archive"):
        portc.fetch_project(portc.Manifest(recipe), force=True)

    assert marker.read_text() == "keep\n"


def test_write_recipe_records_link_args(tmp_path):
    path = tmp_path / "portc.toml"
    portc.write_recipe(
        path,
        {
            "upstream": {"name": "example"},
            "native": {"build": ["make"]},
            "translate": {
                "targets": ["app"],
                "opt_level": "auto",
                "cflags": [],
                "strip": [],
                "link_args": ["-rdynamic"],
                "comments": True,
            },
        },
    )

    data = tomllib.loads(path.read_text())

    assert data["translate"]["link_args"] == ["-rdynamic"]
    assert data["translate"]["macros"] is True
    assert data["translate"]["fields"] is True
    assert data["translate"]["comments"] is True


def test_file_decls_skips_only_the_malformed_node():
    document = {
        "kind": "TranslationUnitDecl",
        "inner": [
            {
                "kind": "VarDecl",
                "name": "good",
                "mangledName": "good",
                "loc": {},
                "range": {
                    "begin": {"offset": 0},
                    "end": {"offset": 5},
                },
                "inner": [],
            },
            {
                "kind": "VarDecl",
                "name": "broken",
                "loc": {},
                "range": "not a range",
                "inner": [],
            },
            "not an AST node",
        ],
    }
    skipped: list[str] = []

    decls = portcomments._file_decls(document, skipped)

    assert [decl["name"] for decl in decls] == ["good"]
    assert skipped and "broken" in skipped[0]


def test_annotate_skips_only_the_failed_comment_location(tmp_path, monkeypatch, capsys):
    source = tmp_path / "sample.c"
    source.write_text("/* first */\nint a;\n/* second */\nint b;\n")
    text = source.read_bytes()
    first = text.index(b"int a")
    second = text.index(b"int b")
    document = {
        "kind": "TranslationUnitDecl",
        "inner": [
            {
                "kind": "VarDecl",
                "name": "a",
                "mangledName": "a",
                "loc": {},
                "range": {
                    "begin": {"offset": first},
                    "end": {"offset": first + 5},
                },
                "inner": [],
            },
            {
                "kind": "VarDecl",
                "name": "b",
                "mangledName": "b",
                "loc": {},
                "range": {
                    "begin": {"offset": second},
                    "end": {"offset": second + 5},
                },
                "inner": [],
            },
        ],
    }

    class Result:
        stdout = json.dumps(document)

    monkeypatch.setattr(portlib, "run", lambda *args, **kwargs: Result())
    real_leading_comments = portcomments._leading_comments

    def flaky_leading_comments(contents: bytes, position: int):
        if position == first:
            raise RuntimeError("injected failure")
        return real_leading_comments(contents, position)

    monkeypatch.setattr(portcomments, "_leading_comments", flaky_leading_comments)

    annotated = portcomments.annotate(
        "@a = global i32 0\n@b = global i32 0\n",
        source=source,
        cflags=[],
        clang="clang",
        cwd=tmp_path,
    )

    assert "first" not in annotated
    assert "second" in annotated
    assert "skipped 1 comment location" in capsys.readouterr().err


def test_normalize_strips_native_extension_hints():
    ir = """\
define zeroext i1 @flag(i8 signext %value) {
entry:
  ret i1 true
}

declare void @consume(i8 zeroext)
"""

    normalized = portlib.normalize(ir)

    assert "zeroext" not in normalized
    assert "signext" not in normalized
    assert portlib.strip_extension_hints('!0 = !{!"signext"}') == '!0 = !{!"signext"}'
