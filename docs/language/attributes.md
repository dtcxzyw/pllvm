# Attributes and Defaults

LLVM attributes and metadata keep their LLVM spelling and semantics. The
[LLVM LangRef](https://llvm.org/docs/LangRef.html) is the reference for the
attribute vocabulary; pllvm does not duplicate it. What follows is the small set
of defaults and opt-outs that pllvm adds.

## Default policy

pllvm adds no implicit language attributes beyond ABI facts selected by clang. A
wrong default can miscompile a program, so an attribute is on by default only
when the language semantics or the target ABI guarantee it for every well-formed
program. The ABI facts are the C-boundary attributes from `importC` and
`#[c_export]`, plus the integer extension attributes described below.

Two defaults are opt-in:

- `--default-nounwind` adds `nounwind` to defined functions, declarations,
  `importC` declarations, and eligible call sites. `may_unwind` opts out.
- `--default-noundef` adds `noundef` to parameters and non-void returns of
  defined functions and `importC` declarations. `maybe_undef` opts out.

Both are semantic contracts: violating them is undefined behavior, at `-O0` as
well as optimized. They can also be set in the manifest under `[codegen]`.

`mustprogress` is never defaulted or inferred. It promises forward progress,
makes infinite loops undefined, and enables loop deletion, so it requires an
explicit opt-in.

The frontend emits source attributes, ABI facts, and facts that lowering would
erase, such as debug locations, alias scopes, provenance, and source ranges.
Facts LLVM can infer from IR, such as `willreturn`, `norecurse`, `nofree`,
`nosync`, memory effects, capture facts, and ranges, are left to LLVM.

## Opt-out pseudo-attributes

These source attributes control defaults and are not emitted to LLVM IR:

| Attribute | Scope | Effect |
|---|---|---|
| `may_unwind` | function, declaration, or call site | Suppress default `nounwind`. |
| `maybe_undef` | parameter or return | Suppress default `noundef`. |
| `no_default_attributes` | function | Disable all implicit defaults for the function. |

Writing `nounwind` together with `may_unwind`, or `noundef` together with
`maybe_undef`, is an error.

## Test attributes

`#[test]` marks a `void ()` function for the package test harness.
`#[ignore]` marks a test as skipped by default. Both are source-only
attributes; they do not appear in LLVM IR.

```llvm
#[test]
define void @answer() {
entry:
  ret void
}

#[test]
#[ignore]
define void @slow() {
entry:
  ret void
}
```

`#[test]` is only valid on a function definition with no parameters and a
`void` return. `#[ignore]` requires `#[test]`. See [Testing](../guide/testing.md)
for the runner and assertion helpers.

## Fast-math defaults

Fast-math flags are permissions, not language defaults. They are never implicit
without a compiler switch, file directive, function attribute, or instruction
flag.

There are four levels, highest precedence first:

1. Explicit instruction flags or instruction `fastmath(...)`.
2. Function `fastmath(...)`.
3. File `fastmath_default(...)`.
4. Compiler `--default-fast-math` or manifest `[codegen] default-fast-math`.

`none` at any level clears lower levels instead of inheriting them. `strictfp`
disables fast-math defaults and rejects explicit fast-math flags.
`fastmath_default(...)` may appear at most once per file, before other items.

```llvm
fastmath_default(nnan, contract)

define float @f(float %x, float %y) fastmath(nnan, contract) {
entry:
  %r = fadd float %x, %y                ; nnan + contract
  %s = fmul fast float %r, 2.0          ; explicit flags override
  %t = fdiv fastmath(none) float %s, %y ; clear defaults
  ret float %t
}
```

Flags are `nnan`, `ninf`, `nsz`, `arcp`, `contract`, `afn`, and `reassoc`;
`fast` is the aggregate shorthand. Defaults apply to source-level
floating-point arithmetic and compares, not to calls or constrained FP
intrinsics. Template bodies use the defining file's default, so `linkonce_odr`
instantiations are consistent across modules.

## Targets

Target settings have three levels: the build target, per-function overrides,
and target-specific LLVM attributes.

### Build target

`--target <triple>` selects the target triple and data layout. Sources cannot
override either. The package `[codegen]` table sets module defaults:

```toml
[codegen]
target-cpu = "x86-64-v3"
target-features = ["+avx2", "-avx512f"]
tune-cpu = "generic"
```

The defaults apply to every function that does not override them.

### Function target

A non-external function definition may override the defaults:

```llvm
#[target(cpu = "x86-64-v3", features = ["+avx2", "-avx512f"], tune = "generic")]
define void @f() {
entry:
  ret void
}
```

`cpu`, `tune`, and `features` are optional; omitted fields inherit the build
target. `features` is a list of LLVM feature deltas: `+` enables and `-`
disables. The compiler validates names against the selected target and maps them
to LLVM's `"target-cpu"`, `"target-features"`, and `"tune-cpu"` attributes.

`#[target]` is allowed only on non-external function definitions. It is not an
ABI escape hatch: `importC`, `#[c_export]`, and hand-written declarations use
the C ABI. Use a wrapper when a C-facing function needs different target
settings. The selection is recorded in the interface for visible functions.

`#[target]` does not change `#[cfg]` evaluation.
`#[cfg(target_feature = "...")]` still tests the build target; the attribute
enables codegen features for the function. Calling a function with stronger
features is the caller's responsibility; there is no automatic target cloning.

### Target-specific attributes

Target-specific LLVM attributes use their LLVM spelling and are gated with
`#[cfg]`:

```llvm
#[cfg(target_arch = "aarch64")]
define void @f() "aarch64_vector_pcs" {
entry:
  ret void
}
```

`target_arch` and `target_os` use the same names as Rust. Apple Silicon is
`aarch64`, not `arm64`, and macOS is `macos`, not `darwin`. This keeps a
condition written once portable across pllvm and Rust tooling.

The compiler checks that the attribute is known for the selected target and
linked LLVM version. Attributes that change the ABI are ABI facts, not
performance hints; at a C boundary, ABI lowering owns them.

## Extension attributes

`signext` and `zeroext` are directional:

- On a call-site argument or a function return, they ask codegen to extend the
  value to the target ABI extent.
- On a function argument or a call-site return, they state that the value is
  assumed extended; otherwise the behavior is undefined.

The attributes do not have to match on both sides, but matching them is
recommended. Without an extension attribute, target lowering chooses how to
extend the value.

For non-external functions, the compiler asks clang's target ABI for each
signless integer parameter and return, then adds `signext` or `zeroext` when the
ABI requires one. A hand-written `declare` is an external boundary and gets no
implicit attribute; write one at the declaration and call sites if needed.
pllvm does not emit `noext`.

```llvm
declare void @take_signed(i8 signext)
declare void @take_unsigned(i8 zeroext)
```

Codegen defaults such as `optnone` at `-O0`, `uwtable` on platforms that expect
unwind tables, and target CPU and features come from the profile or target, not
from per-declaration annotations.

## Attribute payloads

Structured payloads keep their LLVM meaning and are emitted through LLVM's
attribute constructors:

- `memory(...)` with location and access pairs, including `argmem`,
  `inaccessiblemem`, `errnomem`, `othermem`, `target_mem0`, and `target_mem1`.
- `captures(...)` with `address`, `address_is_null`, `provenance`,
  `read_provenance`, `ret:`, and `none`.
- `allocsize(...)`, `range(...)`, `vscale_range(...)`, `allockind(...)`,
  `nofpclass(...)`, `dereferenceable(...)`, `dereferenceable_or_null(...)`,
  `align(...)`, and `alignstack(...)`.
- ABI type attributes `byval`, `byref`, `sret`, `preallocated`, and `inalloca`,
  with their trailing alignment operand when present.

Target-prefixed string attributes with the `x86_`, `aarch64_`, `riscv_`, and
`amdgpu_` prefixes are checked against the selected triple. Other attributes,
including target-prefixed ones not listed here, are preserved for LLVM.

For a practical checklist of facts a conventional frontend would add for you,
see [Writing fast IR](../guide/performance.md).
