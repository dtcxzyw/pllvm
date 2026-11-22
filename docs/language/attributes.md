# Attributes and Codegen Defaults

LLVM IR attributes and metadata keep their LLVM spelling and semantics. The
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) is the reference
for the attribute vocabulary; pllvm does not maintain a copy. This page covers
the defaults and opt-outs that pllvm adds.

## Default policy

pllvm adds no implicit language attribute defaults. A wrong default is a
miscompile, so an attribute is default-on only when the language semantics
guarantee it for every well-formed program.

Two defaults can be enabled per compilation:

- `--default-nounwind` adds `nounwind` to defined functions, manual
  declarations, `importC` declarations, and eligible call sites. `may_unwind`
  opts out.
- `--default-noundef` adds `noundef` to parameters and returns of defined
  functions and `importC` declarations. `maybe_undef` opts out.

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

## Attribute vocabulary

Use the LLVM LangRef for function, parameter, call-site, instruction, global,
and metadata attributes. pllvm accepts them with their LLVM meaning.

Everything semantic, ABI-specific, or target-specific is explicit. The frontend
does not infer overflow flags, fast-math, aliasing, alignment, nullability,
calling conventions, or ABI attributes; `importC` generates the ABI attributes
required by the C header.

`signext` and `zeroext` are ABI facts, not integer-width defaults. A
hand-written C ABI declaration must spell them to match the target C ABI;
`importC` derives them from the C header, and `#[c_export]` handles them in the
generated C wrapper. Ordinary internal functions do not need them. Prefer
`importC` or `#[c_export]` at a C boundary; a hand-written declaration is not
validated against a C prototype.

These attributes are target-specific ABI contracts, not portability-neutral
tuning knobs. Do not choose them per target for performance; let `importC` or
`#[c_export]` derive them, and use `!range` or a known non-negative value when
the goal is to let LLVM choose a cheaper extension instruction.

```llvm
declare void @take_signed(i8 signext)
declare void @take_unsigned(i8 zeroext)
```

Codegen and profile defaults such as `optnone` at `-O0`, `uwtable` on platforms
that expect unwind tables, and target CPU and features are set by the build
profile or target, not written per declaration.

For the source-level checklist of facts a conventional frontend would add for
you, see [Writing Fast IR](../guide/performance.md).
