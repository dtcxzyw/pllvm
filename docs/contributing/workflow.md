# Development Workflow

## Git

- Commit directly to `main`; there is no pull-request requirement.
- Preserve a linear history. Do not force push.
- Do not amend commits that have already been pushed.
- Start from a clean worktree. Review and commit prior changes before beginning
  new work.
- Never commit temporary files, scratch artifacts, or design notes.
- Split commits by logical unit so they stay focused and reviewable.

## Commit messages

Use LLVM-style messages: a concise imperative title, optionally prefixed with a
bracketed component tag such as `[Parser]`, `[Docs]`, or `[Tooling]`, followed by
a blank line and a body explaining what changed, why, and what was validated. Do
not use Conventional Commits prefixes.

```text
[Parser] Reject duplicate template parameters

Report a diagnostic at the second parameter declaration instead of
silently reusing the first. Add a lit test for the error and a unit
test for the parameter table.
```

## Code style

- Follow the LLVM coding standards and the checked-in `.clang-format`.
- Use the C++ standard required by the pinned LLVM release.
- Use two-space indentation, 80 columns, `camelCase` functions, `PascalCase`
  types and members, and namespace `pllvm`.
- Use LLVM ADTs and error types: `StringRef`, `ArrayRef`, `SmallVector`,
  `DenseMap`, `unique_ptr`, `Error`, and `Expected`.
- Avoid unnecessary copies and owning strings in core data structures.
- Do not use exceptions or RTTI. Use `llvm_unreachable` for invariants and the
  diagnostic engine for user errors.
- Run `clang-format` and `clang-tidy`; warnings are errors in CI.

## Pre-commit

Install the hooks once:

```sh
uv run pre-commit install
```

The hooks include Ruff, clang-format, clang-tidy, the SPDX header check, and
repository hygiene checks. Ruff reads its configuration from `pyproject.toml`.
Run the hooks on all files before a commit:

```sh
uv run pre-commit run --all-files
```

Never bypass hooks with `--no-verify`.

## Documentation

Committed documentation lives under `docs/` and is written for human readers.
Keep pages concise and task-oriented, link instead of duplicating explanations,
and organize material by reader. Working notes and design scratch material are
not committed.

The manual is an mdBook. Build it from the repository root with mdBook 0.5:

```sh
mdbook build
mdbook serve --open
```

The output is written to `build/book`. CI builds the book on pull requests and
deploys `main` to GitHub Pages.

New behavior needs documentation in the language reference or user guide. A
change that affects generated IR, the C ABI, or the command-line interface also
needs a test.

## Releases

pllvm's major version equals the linked LLVM major version. Development tracks
LLVM nightly; a release line pins an LLVM release branch. Source compatibility
is guaranteed within a release minor line; nightly compatibility is best-effort.
Binary compatibility follows the platform ABI and clang.
