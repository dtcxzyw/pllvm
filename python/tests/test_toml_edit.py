"""Tests for comment-preserving TOML editing."""

from __future__ import annotations

import tomlkit


def test_tomlkit_preserves_comments() -> None:
    text = """# manifest comment
[package]
name = "demo"  # inline comment
version = "0.1.0"

[dependencies]
foo = { git = "https://example.com/foo", rev = "abc" }  # keep
"""

    document = tomlkit.parse(text)
    document["dependencies"]["bar"] = {"path": "../bar"}
    output = tomlkit.dumps(document)

    assert "# manifest comment" in output
    assert 'name = "demo"  # inline comment' in output
    assert "# keep" in output
