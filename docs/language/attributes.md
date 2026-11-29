# Attributes and Codegen Defaults

LLVM IR attributes and metadata keep their LLVM spelling and semantics. The
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) is the reference
for the attribute vocabulary; pllvm does not maintain a copy. This page covers
the defaults and opt-outs that pllvm adds.

## Default policy

pllvm adds no implicit language attribute defaults beyond ABI facts selected
by clang. A wrong default is a miscompile, so an attribute is default-on only
when the language semantics or the selected target ABI guarantee it for every
well-formed program. The target ABI facts are the C-boundary attributes from
`importC`/`#[c_export]` and the integer extension attributes described below.

Two defaults can be enabled per compilation:

- `--default-nounwind` adds `nounwind` to defined functions, manual
  declarations, `importC` declarations, and eligible call sites. `may_unwind`
  opts out.
- `--default-noundef` adds `noundef` to parameters and non-void returns of
  defined functions and `importC` declarations. `maybe_undef` opts out.

Both switches are semantic contracts: violating them is undefined behavior, and
they apply at `-O0` as well as optimized builds. They can also be set in the
package manifest under `[codegen]`.

`mustprogress` is never defaulted or inferred. It promises forward progress,
makes infinite loops undefined, and enables loop deletion, so it is explicit
opt-in only.

The frontend emits explicit source attributes, ABI facts from `importC` and C
lowering, and source facts that lowering would erase, such as debug locations,
alias scopes, provenance, and source ranges. Facts that LLVM's middle-end can
infer from IR, such as `willreturn`, `norecurse`, `nofree`, `nosync`, memory
effects, capture facts, and ranges, are left to LLVM.

## Opt-out pseudo-attributes

These source attributes control defaults and are not emitted to LLVM IR:

| Attribute | Scope | Effect |
|---|---|---|
| `may_unwind` | function, declaration, or call site | Suppress default `nounwind`. |
| `maybe_undef` | parameter or return | Suppress default `noundef`. |
| `no_default_attributes` | function | Disable all implicit defaults for the function. |

Writing `nounwind` together with `may_unwind`, or `noundef` together with
`maybe_undef`, is an error.

## Fast-math defaults

Fast-math flags are permissions, not language defaults. They are never implicit
without a compiler switch, file directive, function attribute, or instruction
flag.

There are four levels, highest precedence first:

1. Explicit instruction flags or instruction `fastmath(...)`.
2. Function `fastmath(...)`.
3. File `fastmath_default(...)`.
4. Compiler `--default-fast-math` or manifest `[codegen] default-fast-math`.

`none` at any level clears the lower levels instead of inheriting them.
`strictfp` disables fast-math defaults and rejects explicit fast-math flags.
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
`fast` is the aggregate shorthand. Defaults apply to source-level floating-point
arithmetic and compares, not to calls or constrained FP intrinsics. Template
bodies use the defining file's default, so `linkonce_odr` instantiations are
consistent across modules.

## Target attributes

Target settings have three levels: the build target, per-function overrides, and
target-specific LLVM attributes.

### Build target

`--target <triple>` selects the target triple and data layout. Source files
cannot override either; the compiler sets them from the build target. The
package `[codegen]` table sets the module defaults for CPU, features, and
tuning:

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

- `cpu`, `tune`, and `features` are optional; omitted fields inherit the build
  target.
- `features` is a list of LLVM feature deltas: `+` enables, `-` disables.
- The compiler validates CPU and feature names against the selected target and
  maps the attribute to LLVM's `"target-cpu"`, `"target-features"`, and
  `"tune-cpu"` function attributes.
- `#[target]` is allowed only on non-external function definitions. It is not
  an ABI escape hatch. `importC`, `#[c_export]`, and hand-written `declare` use
  the C ABI; use a wrapper if a C-facing function needs different target
  settings.
- The selection is recorded in the module interface for functions visible to
  importers.
- `#[target]` does not change `#[cfg]` evaluation.
  `#[cfg(target_feature = "...")]` still tests the build target; the attribute
  enables codegen features for the function. Target-specific intrinsics for
  those features are allowed in the function. Feature names encoded in the
  intrinsic name are checked directly; families that do not encode a feature
  use target-specific mappings for ARM, AArch64, x86, RISC-V, PowerPC, MIPS,
  LoongArch, Hexagon, VE, and WebAssembly. Unclassifiable RISC-V intrinsics
  are rejected. NVPTX intrinsics require an SM feature, AMDGPU
  intrinsics require a GPU ISA feature, and SPIR-V intrinsics are rejected
  because SPIR-V capabilities are not represented as LLVM target features.
- Calling a function with stronger features is the caller's responsibility.
  There is no automatic target cloning; write manual dispatch with `#[cfg]` and
  function pointers.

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

The compiler checks that the attribute is known for the selected target and
linked LLVM version. Attributes that change the ABI are ABI facts, not
performance hints; at a C boundary, ABI lowering owns them.

## Attribute vocabulary

Use the LLVM LangRef for function, parameter, call-site, instruction, global,
and metadata attributes. pllvm accepts them with their LLVM meaning.

Everything semantic or target-specific is explicit. The frontend does not infer
overflow flags, fast-math, aliasing, alignment, nullability, or calling
conventions. `importC` generates the ABI attributes required by the C header.

`signext` and `zeroext` are extension attributes, not integer-width defaults.
They are directional:

- On a call-site argument or a function return, they ask codegen to extend the
  value to the target ABI extent.
- On a function argument or a call-site return, they state that the value is
  assumed extended; otherwise the behavior is undefined.

The attributes do not have to match on both sides. A mismatch can be
well-defined when the lowered ABI is compatible, but matching them is
recommended. If no extension attribute is present, LLVM's target lowering
chooses how to extend the value.

For non-external functions, the compiler asks clang's target ABI for each
signless integer parameter and return and adds `signext` or `zeroext` when the
ABI requires one. There is no target table in pllvm; the same ABI hook used by
`importC` and `#[c_export]` supplies the policy. A `pllvm` module therefore
records the attributes for the target it was built for, and importers observe
the interface's attributes. A hand-written `declare` is an external boundary
and gets no implicit attribute; write one at the declaration and call sites if
that ABI requires it.

pllvm does not emit `noext`. For an external boundary, do not choose a different
extension per target as a performance knob; use the target ABI.

```llvm
declare void @take_signed(i8 signext)
declare void @take_unsigned(i8 zeroext)
```

Codegen and profile defaults such as `optnone` at `-O0`, `uwtable` on platforms
that expect unwind tables, and target CPU and features are set by the build
profile or target, not written per declaration.

For the source-level checklist of facts a conventional frontend would add for
you, see [Writing Fast IR](../guide/performance.md).

## Attribute payloads

Structured payloads keep their LLVM meaning and are emitted through LLVM's
attribute constructors rather than as opaque strings:

- `memory(...)` with location and access pairs, including `argmem`,
  `inaccessiblemem`, `errnomem`, `othermem`, `target_mem0`, and
  `target_mem1`.
- `captures(...)` with `address`, `address_is_null`, `provenance`,
  `read_provenance`, `ret:`, and `none`.
- `allocsize(...)`, `range(...)`, `vscale_range(...)`, `allockind(...)`,
  `nofpclass(...)`, `dereferenceable(...)`, `dereferenceable_or_null(...)`,
  `align(...)`, and `alignstack(...)`.
- ABI type attributes `byval`, `byref`, `sret`, `preallocated`, and
  `inalloca`, with their trailing alignment operand when present.

Target-prefixed string attributes with the `x86_`, `aarch64_`, `riscv_`, and
`amdgpu_` prefixes are checked against the selected target triple. Other
attributes, including target-prefixed ones this list does not cover, are
preserved for LLVM.
