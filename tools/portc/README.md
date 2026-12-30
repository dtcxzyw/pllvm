# portc: generate a normal pllvm project from C

`portc` translates an upstream C build into a normal pllvm package. It does
not own the final build: the generated project has `pllvm.toml` and `src/*.pll`,
and is built with the ordinary `pllvm build` command. It is installed with the
toolchain.

## Quick start

The libyaml port can be generated with:

```sh
portc new libyaml \
  --source /path/to/yaml-0.2.5.tar.gz \
  --sha256 c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4 \
  --version 0.2.5 --license MIT --license-file License \
  --description 'YAML 1.1 parser and emitter' \
  --configure './configure --disable-shared' \
  --build 'make' --cflags '-O2 -g' --jobs 16
```

`--source` is a local archive path. `fetch` reuses an existing `vendor/` tree,
and generated packages never download anything; only bootstrapping a missing
vendor tree needs the archive.

After generation:

```sh
make -C libyaml
# or
cd libyaml && pllvm build --release
```

The binaries are in `build/release/`.

## Generated project

```text
libyaml/
  portc.toml       generation recipe: upstream, native build, translation
  pllvm.toml       normal package manifest
  src/
    run-parser.pll
    port/
      src/api.pll
      ...
  vendor/          unmodified upstream release
  build/native-src native build used for command discovery
```

`pllvm.toml` contains `[package]`, one `[[bin]]` per executable, optional
`[build] libs`, and a release profile. It has no porting-specific sections.
Optimization is a normal project profile:

```toml
[profile.release]
opt-level = 3
```

All `.pll` files under `src/` that are not a `[lib]`/`[[bin]]` entry are
precompiled and linked into every package binary as support objects. That is
what lets a C-style multi-translation-unit port work without an explicit module
list. `[build] libs` names native libraries for the linker, and
`[build] link-args` carries non-library linker arguments such as `-rdynamic`.
Module paths are not written into `.pll`; pllvm derives them from the package
and source names.

## How generation works

1. Use the local upstream archive named by `[upstream] source`, check its
   SHA256, and unpack it to `vendor/`.
2. Copy the vendor tree to `build/native-src/` and run the upstream configure
   and build commands there.
3. A small compiler wrapper records every compile and link command, then runs
   the real clang. This works with make, autotools, libtool, CMake, and Meson.
4. Compile each C translation unit at the selected frontend level with
   `-Xclang -disable-llvm-passes`, run `opt -passes=sroa,instnamer`, name C
   struct fields and rewrite GEP indices, strip host metadata, and validate the
   module with pllvm.
5. Determine the C objects behind each native executable, find the object that
   defines `main`, and generate:
   - `src/<binary>.pll` for each executable's main module;
   - `src/port/.../<stem>.pll` for the shared non-main modules.
6. Write `pllvm.toml`, `Makefile`, and `README.md`.
7. `pllvm build --release` precompiles every module under `src/`, links the
   support objects into each binary, and produces `build/release/*`.

A second `portc generate` reuses the native tree and command log and only
regenerates the pllvm package.

## Frontend IR

The frontend level is `[translate] opt_level`, default `auto`. `auto` follows
the native compile command's `-O` flag, fallback `-O2`; `-O0` is rejected
because it suppresses TBAA, lifetime, and other frontend metadata.

The IR pipeline is:

```text
clang -O2 -Xclang -disable-llvm-passes -S -emit-llvm
  -> llvm-as
  -> opt -passes=sroa,instnamer
  -> normalize host target metadata
  -> strip signext/zeroext extension hints
  -> pllvm module
```

SROA promotes locals to SSA. `instnamer` gives unnamed values stable names. The
AST/layout pass then adds struct field names and rewrites positional GEP
indices. Native `signext` and `zeroext` hints are removed; pllvm re-derives
them from clang's target ABI when building. `instcombine` and `simplifycfg`
are not run during preprocessing. On the
tested projects, `llvm.expect`, `llvm.assume`, `llvm.objectsize`,
`llvm.prefetch`, `llvm.stacksave`/`stackrestore`, `llvm.*.with.overflow`, TBAA,
and lifetime markers all reach pllvm directly; `mem2reg` after SROA was a
no-op.

C `__FILE__` is compiled through a per-module placeholder string. The
placeholder global is replaced with a reference to pllvm's builtin
`@__FILE__` global and removed, so no random token or host path remains in the
`.pll`. `__LINE__`, `__func__`, `__DATE__`, and `__TIME__` are still expanded
by clang; `__LINE__` and `__func__` are source-correct, while `__DATE__` and
`__TIME__` follow the upstream build timestamp.

## Source comments

`[translate] comments` defaults to `true` and copies upstream comments into the
generated module. No separate command is needed: `portc new` and
`portc generate` run comment extraction for every translated module. A plain
`portc build` only rebuilds existing `.pll` files; pass `--regenerate` (or run
`generate` first) when the upstream sources or comment settings changed.

- A comment block immediately before a file-scope declaration is placed before
  the matching function, global, or structure type.
- A comment inside a function body is placed before the first instruction whose
  debug location is at or after the comment.

The translated file is compiled with `-gline-tables-only` so instructions carry
source lines. After the comments are placed, the debug metadata is removed and
the remaining metadata is renumbered, so the output stays deterministic and
contains no host paths. Comments change no instructions: regenerating
tinyexpr-portc produced a byte-identical object and the same benchmark values.

Comment extraction is best effort per comment location. A declaration, body,
or individual comment whose clang location cannot be mapped is skipped with a
warning while every other comment in the same translation unit is still
attached. Only a total failure, such as an unreadable AST dump, or an
annotated module that fails pllvm validation falls back to the whole module
without comments; that fallback is reported and affects only that module.

Declaration lookup uses the clang JSON AST of the translation unit. That dump
covers every included system header, so it is the slowest step for large
files. Comments and struct field names share it; set both `comments = false`
and `fields = false` to skip it. Only declarations from the translated file
are considered, so an inline function defined in a header keeps no comment.

## Struct field names

`[translate] fields` defaults to `true`. C struct declarations keep their field
names in the generated type, and positional GEP indices in the input IR are
rewritten to field designators:

```llvm
%struct.client = type { i64 id, ptr querybuf, i32 flags }

%q = getelementptr inbounds %struct.client, ptr %c, i32 0, i32 .querybuf
```

The pass uses clang's JSON AST for field names and its record-layout dump for
offsets. It also rewrites global byte-offset GEPs, which clang emits for direct
global field accesses:

```llvm
; clang output
getelementptr inbounds nuw (i8, ptr @server, i64 6912)

; generated pllvm
getelementptr inbounds nuw (%struct.redisServer, ptr @server,
                             i32 0, i32 .hz)
```

Rewriting is conservative. A record whose field count does not match the LLVM
struct, such as a union, bitfield, or storage-layout fallback, keeps numeric
indices. A byte offset that cannot be mapped to exactly one field path also
stays numeric. Current clang versions emit byte-offset GEPs for local struct
accesses; those stay numeric, while the record type still carries the field
names. A module whose rewritten form fails pllvm validation falls back to the
simpler variant with a warning.

Set `fields = false` in the recipe, or pass `--no-fields` to `portc new`, to
skip the pass.

## Integer macro constants

`[translate] macros` defaults to `true`. Object-like macros whose replacement
list is a single integer literal are emitted as named, storage-free pllvm
constants, and attributable uses are rewritten to refer to the name:

```c
#define MAX_CLIENTS 128
int limit = MAX_CLIENTS;
```

```llvm
const $MAX_CLIENTS = i32 128
@limit = global i32 $MAX_CLIENTS
```

A macro used with several LLVM integer types shares one `meta` value and gets
one typed constant per width (`$MAX_CLIENTS`, `$MAX_CLIENTS_64`, ...), so the
value still has a single source line. Constants are erased before code
generation and have no runtime cost.

Mapping is deliberately conservative. It uses clang's `spellingLoc` and
`expansionLoc` to attribute each literal to a macro use; literals with no
macro origin, ambiguous lines with the same value from another expression, and
function-like or expression macros are left as literals. A macro name redefined
to a different integer value in the same translation unit gets a separate
constant for each value. Aggregate indices in `extractvalue` and
`insertvalue` are structural operands and are left unchanged. This prevents an
unrelated `42` from changing when `#define FOO 42` changes. A module whose
rewritten form fails pllvm validation falls back to the original literals with
a warning; other modules are unaffected.

C enum constants are recovered the same way. A use of `GREEN` becomes
`const $GREEN = i32 2`, while an unrelated literal `2` on another line stays
numeric. The pass needs `-gline-tables-only` for attribution even when comments
are disabled. Set `macros = false` in the recipe to skip both macro and enum
constants.

The frontend `opt_level` is separate from the generated project's
`[profile.*] opt-level`: the former controls which clang metadata is emitted
while generating modules, and the latter is the normal pllvm optimization
setting used by `pllvm build`.

## Profiles

Normal pllvm profiles support `opt-level` (`0`-`3`, `s`, `z`), `lto`
(`false`/`thin`/`full`), `debug`, `split-debuginfo`, `debug-info-format`,
`strip`, `codegen-units`, PGO fields, and `[profile.*.cfg]`. `[codegen]` also
supports target CPU/features and codegen defaults. All of these flow through
`ctx.compile()` and `ctx.default_build()`; use `pllvm build --release` or
`--profile <name>`.

## Commands

```sh
portc new NAME --source ARCHIVE [options]  # unpack, generate, and build
portc generate RECIPE                      # regenerate the pllvm package
portc build RECIPE [--regenerate]          # generate if needed, then pllvm build
portc fetch RECIPE                         # unpack the local archive only
portc clean RECIPE                         # pllvm clean
```

Useful generation options:

- `--skip-native` reuses `build/native-src` and `build/commands.jsonl`.
- `--rebuild-native` deletes the native build and command log.
- `--reconfigure` reruns the `[native] configure` commands.
- `--target NAME` selects a native executable; default is all.
- `--link-arg ARG` passes an extra argument to the final linker; repeatable.
- `--no-macros` disables integer macro constants.
- `--no-fields` disables C struct field names and GEP rewriting.
- `--opt-level auto|-O2|-O3` selects the frontend IR level.
- `--jobs N` controls generation and `pllvm build` parallelism.

## Recipe

`portc.toml` is generator input only; it is not read by `pllvm build`.

```toml
[upstream]
name = "libyaml"
version = "0.2.5"
source = "/path/to/yaml-0.2.5.tar.gz"
sha256 = "..."
license = "MIT"
license_file = "License"
description = "YAML 1.1 parser and emitter"

[native]
configure = ["./configure --disable-shared"]
build = ["make"]
stamp = "Makefile"
build_dir = "."
cflags = "-O2 -g"           # keep aligned with the native release build

[translate]
targets = []                # empty: port all native executables
opt_level = "auto"          # clang frontend IR level
cflags = []
strip = []
link_args = []              # extra final-linker arguments, e.g. "-rdynamic"
macros = true               # integer macro -> const $NAME
fields = true               # C struct fields -> GEP field designators
```

`[native] configure` and `[native] build` are shell commands. Placeholders:
`{cc}`, `{cxx}`, `{cflags}`, `{jobs}`, and `{native_src}`.

For CMake:

```toml
[native]
configure = [
  "cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release "
  "-DCMAKE_C_FLAGS_RELEASE='-O2 -g -DNDEBUG' -DCMAKE_C_COMPILER={cc}",
]
build = ["cmake --build build --parallel {jobs}"]
stamp = "build/CMakeCache.txt"
build_dir = "build"
```

`build_dir` is the native output root; it is stripped from generated executable
paths.

## Limits

- C only. C++ compile commands are skipped, and a target that needs them fails.
- Static builds are the reliable path; a target needing a project `.so` is
  reported instead of silently linking the native library.
- The generator replays compiler-driver links. A build that invokes `ld`
  directly or generates its own linker script needs manual work.
- Every non-entry module under `src/` is linked into every binary. A project
  that needs disjoint object sets per binary needs a custom build script.
- Tests are out of scope; the generated package builds and runs, but does not
  create a differential test harness.
