# portc changes made while porting SQLite, curl, git, xz, zstd, jq, PCRE2, and libxml2

These files live under `work/` and are not committed.

## `portc.py`

- **Unique module stems**: pllvm derives module names from file stems and
  requires them to be unique across `src/`. Support modules are renamed with
  `_port`, `_port2`, ... when they collide with a binary name or another
  support module (SQLite, git).
- **`find_main`**: prefer `llvm-nm` symbols and only use a line-anchored
  source pattern when `nm` fails. curl's `tool_easysrc.c` contains the string
  `"int main(...)"`, which previously selected the wrong entry module.
- **Archive members**: an archive stores only basenames. When several
  translation units share a basename (git's `tree.o`, curl's `libcurl.a`
  members), match the member's recorded size to the compiled object. Without
  this, git silently dropped `reftable/tree.o` and failed to link.
- **Comments are best effort per location**: clang JSON locations can be
  macro expansions without a direct `offset`, which previously raised
  `KeyError` / `index out of range` (git, zstd, PCRE2). `portcomments` now
  catches failures per AST node, per declaration, per body, and per comment,
  so a bad location skips only that comment while the rest of the module
  keeps its comments. `portlib.generate_module` still has a last-resort
  fallback if the AST cannot be read at all or the annotated module fails
  pllvm validation; that warning affects only the one translation unit and
  the fallback path still removes debug metadata. Comments remain enabled
  for every port.

## `portlib.py`

- **`replace_file_builtin`**: `__FILE__` can be folded into a larger string
  literal (`__FILE__ ":42"`). Replacing the placeholder changes the byte
  length, so the declared `[N x i8]` size is recomputed. Without this, git's
  `test-lib.c` and `test-example-tap.c` failed LLVM verification.

## Workflow notes

- Git's Makefile overrides `CC`; pass `CC={cc} CXX={cxx}` in the native build.
- xz and zstd can emit assembly or ifunc/constructor code. xz was configured
  with `--disable-assembler --disable-clmul-crc`; zstd builds with
  `ZSTD_NO_ASM=1`.
- GitHub release downloads occasionally fail with a TLS EOF; `curl
  --http1.1` works. A pre-downloaded archive can be placed in
  `build/download/` before `portc generate`.

## Changes made while porting nginx and Redis

### `portc.py`

- **Linker arguments**: `new --link-arg ARG` and `[translate] link_args`
  propagate non-library linker arguments to `[build] link-args` in the
  generated `pllvm.toml`. nginx needs `-Wl,-E`; Redis needs `-rdynamic`.
- **Duplicate archive members**: when several cached objects share a member
  basename and size, identical bytes select one directly; otherwise the
  actual archive member is extracted with `llvm-ar p` and matched by SHA-256.
  Redis's `libxxhash.a` contains two identical `xxhash.o` members.
- **Per-function target features**: `portlib.normalize` keeps
  `target-cpu`/`target-features`/`tune-cpu` on attribute groups whose values
  differ from the module's common baseline. Host-wide defaults are still
  removed. This preserves `__attribute__((target(...)))` functions while
  keeping ordinary modules portable.

### Compiler fixes (committed)

- clang's `"target-features"` strings inside attribute groups are applied to
  the semantic function, so target intrinsics are validated against that
  function rather than the module defaults.
- A bare `uwtable` attribute means `uwtable(sync)`. Treating it as `None`
  removed `.eh_frame` and reduced `backtrace()` to the current frame.
- `--link-arg` and `[build] link-args` pass arbitrary linker-driver arguments
  through to the final link.

### Recipe notes

- Redis: `MALLOC=libc BUILD_TLS=no`, target `src/redis-server`, and
  `GIT_DIR=/nonexistent` so `mkreleasehdr.sh` does not record the enclosing
  pllvm commit.
- nginx: `--with-debug` is required by the upstream test harness; PCRE2,
  OpenSSL, and zlib are system libraries.

## Integer macro constants

- `portmacros.py` recovers object-like macros whose replacement list is one
  integer literal and emits `const $NAME = iN value` in the generated module.
  Uses are attributed through clang's `spellingLoc`/`expansionLoc`, so an
  unrelated literal with the same value is not rewritten. Names used with
  several integer widths share one `meta` value.
- The pass runs by default before comments. It is covered by
  `python/tests/test_portmacros.py`; generated modules that fail validation
  fall back to the original literals.


## Struct field names

- `portfields.py` recovers C struct field names from clang's AST, writes them
  into the generated `%struct.*` type definitions, and rewrites positional GEP
  indices to `i32 .field` designators.
- Global byte-offset GEPs are mapped back to typed field paths with clang's
  record-layout dump. Unions, bitfields, ambiguous offsets, and records whose
  field count does not match the LLVM struct stay numeric.
- The pass runs by default before comment placement. `fields = false` or
  `--no-fields` disables it, and validation failures fall back to the simpler
  variant.


## C enum constants

- The macro pass also maps `DeclRefExpr` uses of C enum constants to named
  pllvm constants. Attribution uses the source offset and verifies the
  identifier bytes, so unrelated same-value literals stay numeric.

## Native extension hints

- `normalize` now removes `signext` and `zeroext` from generated calls,
  declarations, and definitions. They record the native target's choice for a
  narrow C argument, which must not be baked into a portable pllvm module.
