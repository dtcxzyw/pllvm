# Development Workflow

## Git

- Commit directly to `main`; there is no pull-request requirement.
- Preserve a linear history. Do not force push.
- Do not amend commits that have already been pushed.
- Start from a clean worktree. If prior changes are present, review and commit
  the relevant ones before beginning new work.
- Never commit temporary files, scratch artifacts, or ad hoc notes.
- Split commits by logical unit so they stay focused and reviewable.

## Commit messages

Use LLVM-style messages: a concise imperative title, optionally prefixed with a
bracketed component tag such as `[Parser]`, `[Docs]`, or `[Tooling]`, followed by
a blank line and a body explaining what changed, why, and what validation was
performed. Do not use Conventional Commits prefixes.

```
[Parser] Reject duplicate template parameters

Report a diagnostic at the second parameter declaration instead of
silently reusing the first. Add a lit test covering the error and a
unit test for the parameter table.
```

## Code style

- Follow the LLVM coding standards and the checked-in `.clang-format`.
- Use the C++ standard required by the pinned LLVM release; take it from LLVM's
  build configuration.
- Use two-space indentation, 80 columns, `camelCase` functions, `PascalCase`
  types and members, and namespace `pllvm`.
- Use LLVM ADTs and error types: `StringRef`, `ArrayRef`, `SmallVector`,
  `DenseMap`, `unique_ptr`, `Error`, and `Expected`.
- Avoid unnecessary copies and owning strings in core data structures; prefer
  views, `SmallVector`, `SmallString`, and LLVM algorithms over local
  reimplementations.
- Do not use exceptions or RTTI. Use `llvm_unreachable` for invariants and the
  diagnostic engine for user errors.
- Run `clang-format` and `clang-tidy`; warnings are errors in CI.

## Pre-commit

`.pre-commit-config.yaml` defines the hooks. Install them once:

```sh
uv run pre-commit install
```

Hooks include Ruff, clang-format, clang-tidy, the SPDX header check, and
repository hygiene checks. Ruff reads its configuration from `pyproject.toml`;
run `uv run ruff check .` and `uv run ruff format --check .` to inspect the
Python tree manually. The SPDX check requires
`SPDX-License-Identifier: Apache-2.0` on the first line of each C or C++ source
or header file.

clang-tidy has no persistent result cache. The hook therefore runs
`clang-tidy-diff.py` only on staged changed lines, using
`build/dev/compile_commands.json` or another configured build directory. It
skips with a message before a build directory exists; CI still runs clang-tidy
over the complete tree. Run the hooks on all files before a commit:

```sh
uv run pre-commit run --all-files
```

Never bypass hooks with `--no-verify`.

## Documentation

Committed documentation lives under `docs/` and is written for human readers.
Keep it concise and readable, organize pages by reader and task, and link
instead of duplicating explanations. Working notes and design scratch material
are not committed.

New behavior needs documentation in the language reference or user guide. A
change that affects generated IR, the C ABI, or the command-line interface also
needs a test.

## Releases

pllvm's major version equals the linked LLVM major version. Development tracks
LLVM nightly; a release line pins an LLVM release branch. Source compatibility
is guaranteed within a release minor line; nightly compatibility is best-effort.
Binary compatibility follows the platform ABI and clang.
