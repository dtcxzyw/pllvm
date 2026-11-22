# Attributes and Codegen Defaults

Attributes, metadata, and intrinsic calls keep their LLVM IR spelling and
semantics. pllvm does not maintain a separate attribute vocabulary; the LLVM
Language Reference at the linked revision is authoritative for the accepted
attributes and their operands.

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

## Explicit facts

Everything semantic, ABI-specific, or target-specific is explicit:

- Instruction flags: `nsw`, `nuw`, `exact`, `inbounds`, `nusw`, `nneg`,
  `disjoint`, `samesign`.
- ABI attributes: `byval`, `byref`, `sret`, `zeroext`, `signext`, `inreg`,
  `preallocated`, and related attributes. `importC` generates the ones required
  by the C header.
- Aliasing and value facts: `noalias`, `nonnull`, `align`, `dereferenceable`,
  `range`, `nofpclass`, `captures`.
- Target attributes: `target-cpu`, `target-features`, `tune-cpu`, and
  target-specific attributes.
- Volatile and atomic orderings.

Metadata follows the same rule. `!dbg`, `!prof`, `!alias.scope`, `!noalias`,
`!tbaa`, `!range`, `!nonnull`, `!noundef`, and other LLVM metadata keep their
LLVM spelling and semantics. The frontend preserves source-written metadata and
emits debug and profile metadata when the corresponding build options are
enabled.

Codegen and profile defaults such as `optnone` at `-O0`, `uwtable` on platforms
that expect unwind tables, and target CPU and features are set by the build
profile or target, not written per declaration.

## Examples

```llvm
define i32 @add(i32 %a, i32 %b) nounwind {
entry:
  %r = add nsw i32 %a, %b
  ret i32 %r
}

declare ptr @malloc(i64) nounwind
```

An explicit `nounwind` is always allowed, whether or not
`--default-nounwind` is enabled. The opt-out attributes only affect implicit
defaults.
