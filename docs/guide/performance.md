# Writing Fast IR

pllvm does not lower a high-level language into LLVM IR. The module you write is
the module the optimizer sees. A conventional frontend makes many performance
decisions while lowering: where to put allocas, when to use SSA, which linkage to
choose, which overflow and fast-math flags are valid, and which alias and
alignment facts hold. In pllvm those decisions are part of the source.

The compiler supplies the target triple and data layout, verifies the module,
and hands it to clang. It does not add semantic facts you did not write, apart
from the ABI attributes described in
[Attributes and defaults](../language/attributes.md) and the opt-in defaults you
enable. The [LLVM LangRef](https://llvm.org/docs/LangRef.html) defines the exact
meaning of every instruction, attribute, and metadata node mentioned here.

## Start with the module shape

Keep the module close to what clang would produce for equivalent C. Use the
most private linkage that is correct: helpers that are not part of an interface
should be `private` or `internal`. External linkage blocks interprocedural
optimization and forces the linker to treat the symbol as shared.

Avoid blocks with hundreds of predecessors. The register allocator handles high
fan-in poorly; a single unified return block is the usual exception. Very deep
loop nesting is also expensive for several loop transformations.

The target triple and data layout come from the build target. Set them with
`--target` or the package target settings, not in portable source.

## Stack slots and SSA

Place function-scoped allocas at the top of the entry block, before any call:

```llvm
entry:
  %slot = alloca i32, align 4
  store i32 0, ptr %slot, align 4
  call void @init(ptr %slot)
  br label %loop
```

Calls can be inlined and split the entry block, leaving later allocas outside
it. SROA and mem2reg only promote entry-block allocas; an alloca that cannot be
promoted keeps the function in memory form and limits most of the optimizer.

If a local's address is never taken, keep it in SSA form and omit the alloca.
Use `llvm.lifetime.start` and `llvm.lifetime.end` around stack objects whose
lifetime ends early, and `llvm.invariant.start` and `llvm.invariant.end` for
memory whose contents do not change. These intrinsics enable dead-store
elimination and smaller frames.

## Memory and aggregates

Do not create values of aggregate type. Avoid loading or storing a whole struct
or array and avoid `insertvalue`/`extractvalue` chains. Address individual
fields instead:

```llvm
; Avoid a whole-aggregate load.
%pair = load %Pair, ptr %slot, align 8
%a = extractvalue %Pair %pair, 0

; Prefer a field load.
%a_ptr = getelementptr inbounds %Pair, ptr %slot, i32 0, i32 0
%a = load i32, ptr %a_ptr, align 4
```

Aggregate values are still appropriate in global initializers, in `sret` and
similar attributes, and in the results of intrinsics such as the
`with.overflow` family. Returning a small struct to place several values in
registers is also reasonable.

Avoid loads and stores of non-byte-sized types such as `i1`. Extend to a
byte-sized type when storing, and truncate after loading. Do not store `i8` and
load `i1` from the same location.

```llvm
%byte = zext i1 %flag to i8
store i8 %byte, ptr %slot, align 1

%byte = load i8, ptr %slot, align 1
%flag = trunc i8 %byte to i1
```

For raw memory (copies, unions, and values that may contain uninitialized data or
either a pointer or a non-pointer), use the LLVM byte type: `b8`, `b16`, and so
on. Loading raw memory as `i8`, `i32`, or `i64` puns the type and discards
pointer provenance. The byte type is a mid-end type; at the IR-to-MIR boundary
it lowers to an integer of the same size.

Specify alignment on loads and stores. An omitted alignment is correct, but it
may force slower sequences on targets without efficient unaligned accesses.
Alignment is also a promise: an under-aligned access is undefined behavior.
Atomic accesses always require correct alignment.

```llvm
%v = load i32, ptr %p, align 4
store i32 %v, ptr %q, align 4
%a = load atomic i32, ptr %atomic, seq_cst, align 4
```

## Calls and intrinsics

When a libc or libm function has an LLVM intrinsic counterpart, call the
intrinsic. The optimizer sees the operation and its memory effects directly,
rather than depending on what `TargetLibraryInfo` knows about a symbol. Keep the
library call when the function has no intrinsic, when the program observes
`errno` or floating-point exception flags, or when the address must be stored or
called indirectly.

`llvm.memcpy`, `llvm.memmove`, and `llvm.memset` cover the C copy and fill
functions. Use `llvm.memmove` when the ranges may overlap and `llvm.memcpy` only
when they cannot, and pass `i1 false` for an ordinary non-volatile access.

```llvm
declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)

call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst, ptr align 8 %src,
                                 i64 %size, i1 false)
```

An intrinsic is a direct-call-only value. Keep a declared libc symbol for
function-pointer tables and other indirect uses.

The `llvm.*` math intrinsics (`llvm.sqrt`, `llvm.fabs`, `llvm.floor`, `llvm.fma`,
`llvm.pow`, and the rest) stand in for libm. The
[LangRef](https://llvm.org/docs/LangRef.html#intrinsic-functions) lists their
signatures. Unlike the libm call, an intrinsic does not set `errno`.

```llvm
declare double @llvm.sqrt.f64(double)
%s = call double @llvm.sqrt.f64(double %x)
```

Do not hand-emit the overflow and saturation intrinsics unless you need that
exact code sequence. LLVM reasons about ordinary arithmetic better and forms
those intrinsics late when profitable. Use `llvm.assume` only for a critical
fact that cannot be expressed another way.

## Facts only you can provide

### Integer facts

Write `nsw` and `nuw` when an operation cannot wrap. A wrong flag is undefined
behavior, so add it only when the source semantics justify it. These flags are
especially useful for induction variables and loop bounds.

```llvm
%r = add nsw i32 %a, %b
```

Prefer `zext nneg` over `sext` when the value is known non-negative. `nneg` is
a promise: a negative input makes the result poison. On some targets zero
extension folds into a load while sign extension costs an instruction. When the
fact comes from a load, `!range` metadata can express it instead.

```llvm
; A wider index is truncated to the target's pointer index width.
%idx = zext nneg i32 %i to i64
%p = getelementptr inbounds i32, ptr %base, i64 %idx

%v = load i32, ptr %p, !range !0, align 4
!0 = !{i32 0, i32 100}
```

LLVM extends GEP indices to the target's pointer index width, which comes from
the data layout. When an index is known non-negative and needs widening, use
`zext nneg` instead of relying on implicit sign extension. A wider index type is
fine: GEP truncates it to the target's pointer index width. That width is not a
source-level register width, and portable source should not assume a particular
value for it.

### Pointer facts

Describe pointer arguments and returns with `noalias`, `align`,
`dereferenceable`, and `nonnull` when the function guarantees them. Use
`inbounds` on GEPs that stay within their object. Use `!tbaa` for alias facts
that cannot be derived from the IR, and `!invariant.load` for loads whose memory
does not change.

Prefer a global over `inttoptr` of a constant address; globals carry
dereferenceability information. Use `ptrtoint` and `inttoptr` sparingly because
they interfere with alias analysis.

### Defined values and memory effects

Prefer `poison` to `undef` for values that may be invalid. Mark parameters and
returns `noundef` when the function requires a defined value. With
`--default-noundef`, pllvm adds the attribute for you; it is a contract, not an
optimization hint.

Annotate functions with `memory(none)`, `memory(read)`,
`memory(argmem: readwrite)`, `noreturn`, and `nounwind` when they are true. LLVM
infers some of these, but it cannot infer them for external functions it cannot
analyze. `mustprogress` is never defaulted or inferred; write it only when the
forward-progress promise is intended.

Use fast-math flags only when the numerical permission is real. The compiler
switch, file directive, function attribute, and instruction levels are described
in [Attributes and defaults](../language/attributes.md).

## Control flow and profiles

Keep a loop header's exiting branch as late as practical. If the header exits
before loop-invariant loads, LICM may not hoist them because it cannot prove that
speculation is safe.

Use a consistent comparison form when checking a value against a constant. GVN
removes redundant equalities even when the comparison type is inverted, but it
runs late, so inconsistent forms can miss earlier opportunities.

Add `!prof` metadata for statically known cold paths even without a dynamic
profile:

```llvm
br i1 %cold, label %slow, label %fast, !prof !0
!0 = !{!"branch_weights", i32 1, i32 1000}
```

For a call that can unwind, use `invoke` with an unwind destination containing
`unreachable` when abnormal termination is the only unwind behavior. If the call
neither returns nor needs unwind code here, a `noreturn` call may be clearer.

Avoid ordered and atomic memory operations unless the program needs them; they
are hard to optimize. Avoid extremely wide integer types as well: several passes
have super-linear cost above a few thousand bits.

## Generated code

Templates and macros generate IR; they do not optimize it. The generated
instructions contain exactly the flags, attributes, metadata, and alignment
written in the template or macro body. If an emitted `add` must not wrap, write
`nsw` in the body: the caller cannot add it after monomorphization. The same
applies to fast-math flags and attributes in quoted or builder-generated
instructions.

Quote and splice keep what you actually wrote, not what you intended. A
procedural macro that creates `linkonce_odr` symbols should set fast-math flags
explicitly on generated floating-point instructions, so the instantiating
file's defaults cannot change their meaning.

## Optimization remarks

Optimization remarks explain what the optimizer did, what it skipped, and why.
Use them when the generated code is slower than expected: a remark can show that
a loop was not vectorized, that a call was not inlined, or which analysis
blocked a transformation.

`pllvm compile` accepts clang's remark options:

```sh
pllvm compile -O2 -Rpass=loop-vectorize -Rpass-missed=loop-vectorize loop.pll -o loop.o
pllvm compile -O2 -foptimization-record-file=loop.yaml loop.pll -o loop.o
```

- `-Rpass=<regex>` reports transformations that ran.
- `-Rpass-missed=<regex>` reports transformations that did not run.
- `-Rpass-analysis=<regex>` reports the analysis behind a decision.
- `-R<remark>` enables a named remark group.
- `-foptimization-record*` writes a record for later inspection.
- `-fdiagnostics-show-hotness` adds profile hotness to remarks.

Remarks require object or assembly output; `--emit-llvm` and `--emit-llvm-text`
do not run the clang optimization pipeline. Add `-g` or `-gline-tables-only` to
map remarks to `.pll` lines and columns.

The package commands accept the same options and forward them to every compiler
invocation. Put them before a target name or `--` so the package tool does not
treat them as program arguments. Remark builds bypass the artifact cache.

## A short checklist

- Are function-scoped allocas at the top of the entry block, before calls?
- Are module-local helpers `private` or `internal`?
- Are `nsw` and `nuw` written wherever overflow is impossible?
- Are fast-math and `mustprogress` used only where their promises hold?
- Are pointer arguments and returns annotated with the alias, alignment,
  nullability, and dereferenceability facts that are known?
- Are external functions annotated with their memory effects and unwinding
  behavior?
- Are loads and stores aligned, and are atomics naturally aligned?
- Are booleans and other non-byte-sized values stored as bytes?
- Are library calls with an intrinsic counterpart written as the intrinsic?
- Do templates and macros emit every flag and attribute they rely on?
