# AGENTS

## Project Overview

pllvm is a general-purpose programming language built on a dialect of LLVM IR. It aims to preserve portability across platforms while minimizing information loss, enabling more aggressive optimization. It occupies the level between high-level programming languages and assembly, with its semantics defined on top of the LLVM IR abstract machine.

## User Interaction Rules

- Write all repository content in English and reply to the user in the user's language.
- If requirements or plans are ambiguous, eliminate disagreement instead of guessing: first explore the codebase when that can answer the question, otherwise ask clarifying questions aggressively, preferably one at a time.
- Clarifying questions must drive toward shared understanding by walking the design tree and resolving decision dependencies; each question must cover purpose, constraints, success criteria, or scope boundaries as appropriate, include all viable options, avoid requiring free-form input, and state the recommended answer.
- After the user approves execution, keep going until the full planned task is complete. Do not stop for intermediate progress reports, return control while the approved goal is only partially implemented, or ask whether to continue with obvious next steps, natural follow-ups, or clear previews, summaries, or refinements unless a genuine blocker, real ambiguity, or material risk requires user input.
- If something should obviously be done now, do it instead of deferring it to "later", "next", or a "follow-up". When reviewing or refining in-progress work, immediately implement any concrete fix you understand and that is not blocked.
- Resolve encountered difficulties autonomously whenever possible.

## File Storage Rules

- Store files that must persist but must not be committed to the repository, such as large downloads, under the repository's `work/` directory. Put other temporary files in the default system temporary directory.

## Design and Planning Rules

- Before proposing a design or implementation, inspect the current project context, including relevant files, documentation, and recent changes.
- State assumptions explicitly. If materially different interpretations remain after exploration, surface and resolve them instead of silently choosing one.
- For feature work, behavior changes, and other creative or architectural tasks, complete a design step before implementation. If the request is too broad for one coherent spec or plan, decompose it into smaller subprojects and handle them one at a time.
- After gathering enough context, present 2-3 viable approaches with trade-offs and a recommended option, size the design sections to the topic, and validate the design with the user before implementation.
- Before substantial implementation, define concrete success criteria and explicit checks that prove completion; prefer tests, builds, or other verifiable validation over vague goals.
- Unless the user explicitly asks for a temporary workaround, limited experiment, reduced-scope language design, or backwards compatibility, design and implement the final intended product: complete behavior, durable interfaces, maintainable structure, the full language design rather than a staged or minimal subset, and clean breaking changes instead of compatibility shims during rapid iteration.
- If a requested feature depends on a lower-level prerequisite, implement that prerequisite as part of the work instead of lowering the acceptance bar, trimming scope, or presenting a partial workaround as complete.
- Do not limit the solution to the smallest easy increment or patch size when the correct solution requires broader structural changes. Make decisive, coherent refactors, including renaming APIs, reshaping module boundaries, or replacing flawed internal structures when needed.
- Design systems as small, well-bounded units with clear responsibilities, explicit interfaces, and dependencies that are easy to understand and test independently.
- In existing codebases, follow established patterns unless changing them is necessary to support the current goal.
- Apply YAGNI strictly. Make focused changes, avoid unrelated reformatting or cleanup, and remove only unrequested features, speculative abstractions, unnecessary complexity, or artifacts made unused by your own change unless broader cleanup was requested.

## Parallel Work

- The main agent is encouraged to use parallel subagents in separate worktrees
  when the task decomposes into independent units. Parallelism should reduce
  wall-clock time, not add coordination overhead.
- Only the main agent may create worktrees or spawn subagents. Subagents must
  not spawn further subagents, create worktrees, or split their assignment.
- Partition work by disjoint files or components and state each subagent's
  owned paths. Do not run concurrent tasks that edit the same file, generated
  artifact, public interface, or manifest. If an overlap is unavoidable,
  serialize the work.
- Give each subagent a self-contained prompt: scope, owned paths, acceptance
  checks, worktree path, constraints, and the expected commit. Subagents commit
  in their own worktree and do not push.
- Review each result, run the relevant build and tests, then land the changes on
  `main` as a linear sequence of commits. Use cherry-pick or rebase as
  appropriate; never create merge commits or force push.
- Integrate one worktree at a time and rerun the checks after each
  integration. Do not remove a worktree unless the user explicitly requests
  it; leave integrated worktrees in place for inspection. Never force-remove a
  worktree with uncommitted changes.
- The main agent remains responsible for the final CI state, a clean worktree,
  and consistent documentation.

## Development Conventions

### Environment and toolchain

- Run `./setup.sh` on Linux or macOS, or `./setup.ps1` on Windows, to provision
  the development environment. Both scripts are idempotent and install the
  pinned LLVM/clang, uv, the locked Python tooling, GoogleTest, and the
  pre-commit hook. Windows assumes the Visual Studio C++ workload is installed.
- The development line targets the pinned LLVM nightly branch (currently 24).
  Release builds target the released LLVM majors covered by `release.yml`
  (currently 23). The same source builds against every supported major; select
  version-dependent code with `LLVM_VERSION_MAJOR` and version-dependent tests
  with the lit `llvm-<major>` features. The Linux setup installs versioned
  nightly or release packages from apt.llvm.org and verifies the snapshot or
  release line. The macOS and Windows setup scripts use a matching local
  toolchain, a Homebrew formula, or an explicitly supplied archive.
- The compiler is C++ and links LLVM and clang in-process. MLIR is required by
  the pinned clang build because ClangIR is enabled, but pllvm does not use
  MLIR APIs directly.
- Python tooling is managed by uv through `pyproject.toml` and `uv.lock`.
  Run Python commands with `uv run`; do not create ad hoc environments.

### C++ style

- Follow the LLVM coding standards and the checked-in `.clang-format`.
- Use the same C++ standard as the pinned LLVM release, taken from LLVM's build
  configuration. Do not raise or lower it independently.
- Use two-space indentation, 80 columns, `camelCase` functions, `PascalCase`
  types and members, and namespace `pllvm`.
- Use `using namespace llvm;` at file scope in implementation files and
  headers, and `using namespace llvm::ubi;` in Ubi code, to avoid repetitive
  namespace qualification. Place the directives outside `namespace pllvm`
  (or inside `namespace pllvm::ubi` for Ubi) and keep `llvm::` on identifiers
  that collide with pllvm declarations.
- Use LLVM ADTs and error types: `StringRef`, `ArrayRef`, `SmallVector`,
  `DenseMap`, `unique_ptr`, `Error`, and `Expected`.
- Reuse LLVM and Clang public APIs and utilities instead of reimplementing
  equivalent logic. Use installed public headers and supported CMake targets;
  do not depend on private LLVM internals.
- Avoid unnecessary copies. Pass `StringRef`, `ArrayRef`, `MutableArrayRef`, and
  other views instead of owning containers; pass larger objects by const
  reference; move when ownership transfers.
- Avoid stringly-typed interfaces and `std::string` in core data structures and
  hot paths. Use `StringRef` for views, `SmallString` for scratch storage, and
  `Twine` for temporary formatting; use an owning string only when a stable
  owning value is required.
- Use LLVM containers, allocators, and algorithms instead of local
  reimplementations: `SmallVector`, `DenseMap`, `DenseSet`, `SmallPtrSet`,
  `StringMap`, `SetVector`, `BumpPtrAllocator`, `sort`, `find`, `enumerate`,
  and `zip`. Do not build a custom container or
  algorithm when an LLVM one fits.
- Keep hot paths allocation-light and avoid accidental quadratic behavior.
  Prefer arenas and small-buffer containers; measure and profile before adding
  complexity.
- Do not use exceptions or RTTI. Use `llvm_unreachable` for invariants and the
  diagnostic engine for user errors.
- Handle every case of an internal enum or encoded value explicitly. An
  unreachable or impossible state must be marked with `llvm_unreachable` or an
  `assert`, never with a concrete fallback value. If the value comes from user
  input, validate it and report a diagnostic instead of falling back.
- Run `clang-format` and `clang-tidy`; warnings are errors in CI.

### Reference documentation

- Always follow these LLVM references from the `main` branch:
  - Coding Standards: https://github.com/llvm/llvm-project/blob/main/llvm/docs/CodingStandards.md
  - Programmer's Manual: https://github.com/llvm/llvm-project/blob/main/llvm/docs/ProgrammersManual.md
  - Language Reference: https://github.com/llvm/llvm-project/blob/main/llvm/docs/LangRef.md
- Textual IR is defined against each supported LLVM major version: the pinned
  development line and the released lines in `release.yml`. Do not add
  compatibility paths, tests, or setup steps for other LLVM majors.
- When the pinned LLVM version marks a construct deprecated but still accepts
  it, pllvm rejects it instead of implementing compatibility behavior.
- Before reading any online documentation, download the Markdown source files
  into `work/docs/` and read the local copy. Prefer the raw Markdown sources
  from the tracked GitHub branch over rendered HTML pages.
- Keep cached copies current for the pinned LLVM revision when upstream
  behavior matters.

### Repository layout and build

- Keep the LLVM-like layout: `include/pllvm/`,
  `lib/{Support,Syntax,Parse,SemIR,Sema,IR,Meta,CodeGen,Driver}`,
  `library/`, `tools/pllvm/`, `unittests/`, `test/`, and `docs/`.
  `library/` holds pllvm source shipped with the toolchain; `lib/` holds the
  compiler implementation.
- The frontend has no AST. Parse into a compact postorder `ParseTree`, check
  into `SemIR`, then lower `SemIR` to LLVM IR.
- Organize `docs/` by reader: `language/` for the normative reference,
  `guide/` for task-oriented usage, and `contributing/` for compiler
  architecture and development. `docs/README.md` is the entry point.
- Build with CMake + Ninja. Each component is its own library, and the
  dependency DAG stays acyclic.
- Builder interfaces live in `pllvmIR` so `pllvmMeta` does not depend on
  `pllvmCodeGen`.
- Use `find_package(LLVM CONFIG)`, `find_package(Clang CONFIG)`, and
  `find_package(MLIR CONFIG)`.
- Do not add build steps outside CMake and the Python package tooling.

### Errors and diagnostics

- Return `llvm::Error` or `llvm::Expected<T>` for recoverable failures.
- Report user errors through the diagnostic engine with stable IDs, source
  locations, notes, and fix-its where possible.
- Fatal invariants use `llvm_unreachable`; exceptions are forbidden.
- Every interface exposed to meta code, including the builder, value, quote,
  and reflection interfaces, must validate its handles before use: a handle
  must name a live object of the expected kind, and indices, flags, ordering
  values, and enum values must be legal. Calling a meta interface with an
  invalid, stale, wrong-kind, or out-of-range handle must report a diagnostic
  or return a defined error; it must never reach an assertion or crash. This
  contract covers the meta interface boundary only; undefined behavior in
  user-written IR outside that boundary is not diagnosed.
- Frontend validation exists to keep lowering safe, not to reimplement the
  LLVM verifier. Reject input only when the parser, Sema, or IR builder cannot
  construct LLVM IR, such as an operand shape that would assert during
  construction. When the IR can be built, emit it and let `llvm::verifyModule`
  report semantic errors instead of duplicating verifier rules in the parser.

### Command-line options

- Maintain command-line flags in TableGen `.td` files and generate the parser
  with `llvm-tblgen -gen-opt-parser-defs`; do not add ad hoc `cl::opt` globals.
  Follow "Declaring a Library's Options in TableGen" in LLVM's
  [CommandLine guide](https://github.com/llvm/llvm-project/blob/main/llvm/docs/CommandLine.md#declaring-a-librarys-options-in-tablegen).

### Testing

- Use lit + FileCheck under `test/{Parse,Sema,CodeGen,Meta,Driver,Execution}`.
- Use LLVM's GoogleTest harness under `unittests/{Support,Syntax,SemIR,IR,...}`.
- Put language-feature subdirectories under the owning component suite.
- Keep golden IR deterministic. Add execution tests for behavior and
  cross-target tests for layout and ABI.
- Add fuzz targets for the parser, macro expansion, and template
  instantiation. PGO and debug-info tests follow the documented behavior.
- Python tooling tests use pytest under `python/tests`.

### Documentation

- `docs/` is written for people, not for agents or LLMs. Write it like a
  normal manual that a human reads to understand or use pllvm; `AGENTS.md`
  carries the agent instructions.
- Keep `docs/` concise and readable: focused pages with natural prose, short
  sections, and concrete examples. A reader should be able to follow a page
  from start to finish.
- Link instead of duplicating explanations, and do not pad `docs/` with
  exhaustive inventories, repeated summaries, or pages written only for a
  model to retrieve.
- Keep `docs/README.md` as the entry point, with reading paths that match the
  actual organization.
- Document only what pllvm adds. Do not restate LLVM IR types, instructions,
  attributes, or semantics; link to the
  [LLVM LangRef](https://llvm.org/docs/LangRef.html) instead.
- Never commit working design notes or scratch material; they are not part of
  the documentation.
- Do not add Doxygen, Sphinx, or other documentation generators.
- Comments explain contracts and invariants, not code restatements.

### Dependencies

- Compiler dependencies are LLVM and clang. MLIR is an indirect toolchain
  dependency required by ClangIR in the pinned clang build; do not use MLIR
  APIs directly. Do not add Boost or heavyweight third-party libraries.
- Python runtime tooling uses uv-managed dependencies declared in
  `pyproject.toml`; keep the set small and prefer the standard library where
  practical. Development tools such as pre-commit, lit, and pytest are
  uv-managed and locked in `uv.lock`.
- Vendored code, if unavoidable, lives under `third_party/` with its license
  and a written reason.

### CI and pre-commit

- Pre-commit uses `.pre-commit-config.yaml`; install it with
  `uv run pre-commit install`. Hooks include Ruff, clang-format, and
  repository hygiene checks.
- `ci.yml` runs `uv sync --locked`, `uv run ruff check`,
  `uv run ruff format --check`, `uv run pre-commit run --all-files`, the full
  build/test suite, `clang-tidy`, ASan/UBSan, cross-target builds for aarch64
  and riscv64, aarch64 execution under QEMU, and scheduled fuzzing against the
  latest LLVM nightly on Linux.
- `release.yml` builds and tests the supported released LLVM line on Linux,
  macOS, and Windows. Linux uses apt.llvm.org release packages, Windows uses
  the official LLVM release MSI, and macOS uses Homebrew because LLVM does not
  publish a macOS binary for that line. The pinned nightly major remains the
  merge gate.

### License

- Use the Apache-2.0 SPDX header in every C and C++ source and header file.
  The `check-spdx` pre-commit hook enforces it.

## Git Commit Rules

- Commit directly to `main`; there is no pull-request requirement.
- Preserve a linear history. Do not force push.
- Do not amend commits that have already been pushed.
- Before starting work, ensure the worktree is clean; if prior changes are present, review them and commit the relevant ones before beginning new task work.
- Never commit temporary files, scratch artifacts, ad hoc notes, or other non-durable byproducts.
- Write LLVM-style commit messages: a concise imperative title, optionally prefixed with a bracketed component tag such as `[Docs]`, `[Parser]`, or `[Tooling]`, followed by a blank line and a body that explains what changed, why, and what validation was performed. Do not use Conventional Commits prefixes.
- Split commits by logical unit so they stay focused and reviewable.
- Ensure relevant tests pass before creating a commit, assume pre-commit hooks will run, and do not bypass them with `--no-verify`.
