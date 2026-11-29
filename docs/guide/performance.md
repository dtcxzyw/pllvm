# Writing Fast IR

pllvm does not lower a high-level language into LLVM IR. The IR you write is
the module the optimizer sees. A conventional frontend makes many performance
decisions while lowering: it places allocas, promotes locals to SSA, chooses
linkage, adds `nsw` and fast-math flags, and emits aliasing, alignment, range,
and profile metadata. In pllvm those decisions are part of the source.

The compiler supplies the target triple and data layout from the selected
target, verifies the module, and hands it to clang. It does not add semantic
facts that you did not write, apart from the opt-in defaults described in
[Attributes and Codegen Defaults](../language/attributes.md) and the
target-selected extension attributes on non-external function definitions.
This page is a checklist of what to write by hand. The
[LLVM LangRef](https://llvm.org/docs/LangRef.html) defines the exact syntax and
meaning of the instructions, attributes, and metadata mentioned here. This page
adapts the LLVM [Performance Tips for Frontend
Authors](https://llvm.org/docs/Frontend/PerformanceTips.html) to a language
where the IR is written by hand.

## What is automatic and what is not

| Decision | High-level frontend | pllvm |
|---|---|---|
| Target triple and data layout | Emitted from the target | Supplied by the compiler target |
| Linkage | Chooses `private` or `internal` for local symbols | You write it |
| Alloca placement and SSA promotion | Lowers locals to allocas, then runs mem2reg | You write allocas or SSA |
| Overflow flags | Adds `nsw`/`nuw` from language rules | You write them |
| Fast-math flags | Adds them from compiler options | You write them or opt in |
| Alias, alignment, range, and nullability facts | Adds attributes and metadata | You write them |
| Lifetime and invariant intrinsics | Emits them for stack objects and constants | You call them |
| Loop shape and block fan-in | Produced by the lowering | You write it |

For non-external functions, pllvm asks clang's target ABI for the extension
selected for each integer parameter and return, then records `signext` or
`zeroext` on the definition and interface. `importC` and `#[c_export]` use the
same ABI hook at C boundaries. A hand-written `declare` is an external function
and gets no implicit attribute; write `signext` or `zeroext` yourself at the
declaration and call sites if that ABI requires it.

Target CPU and features use the same split. Set module defaults in `[codegen]`
and override them on a non-external function with `#[target(...)]`. Use
target-specific LLVM attributes with `#[cfg]`, and write manual dispatch when a
function needs features beyond the baseline; there is no automatic target
cloning.

## Module shape

Keep the module close to what clang would produce. The target triple and data
layout come from the selected target; use the compiler target or package
profile rather than hard-coding them in portable source.

Use the most private linkage that is correct. Helpers that are not part of a
module interface should be `private` or `internal`. External linkage blocks
interprocedural optimization and forces the linker to treat the symbol as
shared.

Avoid basic blocks with dozens or hundreds of predecessors. The register
allocator handles high fan-in poorly. A single unified return block is the
usual exception. Also avoid very deep loop nesting; several loop
transformations have super-linear cost in nesting depth.

## Stack slots and SSA

Place an alloca for a function-scoped object at the top of the entry block,
before any call. Calls can be inlined and split the entry block, leaving later
allocas outside it. SROA and mem2reg only eliminate entry-block allocas; an
alloca that cannot be promoted keeps the function in memory form and limits
most of the optimizer.

```llvm
entry:
  %slot = alloca i32, align 4
  store i32 0, ptr %slot, align 4
  call void @init(ptr %slot)
  br label %loop
```

If a local's address is never taken, keep it in SSA form and omit the alloca.
Use `llvm.lifetime.start` and `llvm.lifetime.end` around stack objects whose
lifetime ends before the function returns, and `llvm.invariant.start` and
`llvm.invariant.end` for memory whose contents do not change. These intrinsics
enable dead-store elimination and smaller stack frames.

## Memory and aggregates

Do not create values of aggregate type. Avoid loading or storing a whole
struct or array and avoid `insertvalue` and `extractvalue` chains. Address and
load individual fields instead.

```llvm
; Avoid a whole-aggregate load.
%pair = load %Pair, ptr %slot, align 8
%a = extractvalue %Pair %pair, 0

; Prefer a field load.
%a_ptr = getelementptr inbounds %Pair, ptr %slot, i32 0, i32 0
%a = load i32, ptr %a_ptr, align 4
```

Aggregate values are still fine in global initializers, in `sret` and similar
attributes, and in the return value of an intrinsic such as the `with.overflow`
family. Returning a small struct to place multiple values in registers is also
reasonable.

Avoid loads and stores of non-byte-sized types such as `i1`. Extend to the
next byte-sized type when storing, and truncate after loading. Use one width
consistently; do not store `i8` and load `i1` from the same location.

```llvm
%byte = zext i1 %flag to i8
store i8 %byte, ptr %slot, align 1

%byte = load i8, ptr %slot, align 1
%flag = trunc i8 %byte to i1
```

Use the LLVM byte type for raw memory: `memcpy`/`memmove`-style copies,
unions, and values that may contain uninitialized data or either a pointer or a
non-pointer at run time. Byte types are written `bN`, for example `b8`.
Loading raw memory as an integer type such as `i8`, `i32`, or `i64` puns the
type and discards pointer provenance. The byte type is a mid-end type; at the
IR-to-MIR boundary it lowers to an equi-sized integer, so its bit-level
semantics do not survive codegen.

Specify alignment on loads and stores. Omitted alignment is correct but may
force slower sequences on targets that do not handle unaligned accesses.
Alignment is also a promise: an under-aligned access is undefined behavior.
Atomic loads and stores require correct alignment.

```llvm
%v = load i32, ptr %p, align 4
store i32 %v, ptr %q, align 4
%a = load atomic i32, ptr %atomic, seq_cst, align 4
```

## Library calls and intrinsics

When a libc or libm function you would call has an LLVM intrinsic counterpart,
call the intrinsic. The intrinsic exposes the operation, its arguments, and
its memory effects directly to the optimizer; a library symbol is only as
visible as `TargetLibraryInfo` makes the name. The optimizer can therefore
fold the intrinsic, remove redundant calls, and select a target instruction.
Keep the library call when the function has no intrinsic, when the program
observes `errno` or floating-point exception flags, or when the address must
be stored or called indirectly.

### Memory intrinsics

`llvm.memcpy`, `llvm.memmove`, and `llvm.memset` cover the C copy and fill
functions. Use `llvm.memmove` when the ranges may overlap and `llvm.memcpy`
only when they cannot, and pass `i1 false` for the volatile argument of a
normal access.

```llvm
declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)

call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst, ptr align 8 %src,
                                 i64 %size, i1 false)
```

An intrinsic is a direct-call-only value: the verifier rejects a module that
takes its address or calls it indirectly, so keep a declared libc symbol for
function-pointer tables and other indirect uses.

### Math intrinsics

The `llvm.*` math intrinsics stand in for the libm functions: `llvm.sqrt`,
`llvm.fabs`, `llvm.floor`, `llvm.ceil`, `llvm.trunc`, `llvm.rint`,
`llvm.nearbyint`, `llvm.fma`, `llvm.copysign`, `llvm.powi`, `llvm.pow`,
`llvm.exp`, `llvm.log`, `llvm.log10`, `llvm.sin`, `llvm.cos`, and `llvm.tan`;
the [LangRef](https://llvm.org/docs/LangRef.html#intrinsic-functions) lists
the exact signatures and semantics. Unlike the libm function, an intrinsic
does not trap or set `errno`.

```llvm
declare double @llvm.sqrt.f64(double)
%s = call double @llvm.sqrt.f64(double %x)
```

Use `llvm.powi.f64.i32` for an integer exponent.

This preference covers intrinsics that stand in for a library call. Do not
hand-emit the overflow and saturation intrinsics (`llvm.*.with.overflow`,
`llvm.*.sat`) unless the language requires that exact code sequence: LLVM
reasons about ordinary arithmetic better than about those intrinsics, and it
forms them late when profitable. Apply the same caution to `llvm.assume`: use
it only when there is no other way to express a fact that is critical for
optimization.

## Facts the optimizer cannot infer

### Integer facts

Write `nsw` and `nuw` when the operation is guaranteed not to wrap. A wrong
flag is undefined behavior, so add it only when the source semantics justify
it. These flags are especially valuable for induction variables and loop
bounds.

```llvm
%r = add nsw i32 %a, %b
```

Prefer `zext` over `sext` when the value is known non-negative. On some targets
zero extension folds into a load while sign extension costs an instruction.
`!range` metadata conveys the same fact and lets LLVM rewrite the extension.

```llvm
%idx = zext i32 %i to i64
%p = getelementptr inbounds i32, ptr %base, i64 %idx

%v = load i32, ptr %p, !range !0, align 4
!0 = !{i32 0, i32 100}
```

When a GEP index is non-negative and narrower than the machine register, extend
it with `zext` yourself. LLVM promotes GEP indices to register width and
defaults to sign extension when it has no range information.

### Pointer facts

Describe pointer arguments and returns with `noalias`, `align`,
`dereferenceable`, and `nonnull` when the function guarantees them. Use
`inbounds` on GEPs that stay within their object; it helps alias analysis and
enables other transforms.

Use `!tbaa` for alias facts that cannot be derived from the IR, and
`!invariant.load` for loads whose memory does not change. Prefer a global over
`inttoptr` of a constant address; globals carry dereferenceability information.
Use `ptrtoint` and `inttoptr` sparingly because they interfere with pointer
alias analysis.

### Undefined values and memory effects

Prefer `poison` to `undef` for values that may be invalid. Mark parameters and
returns `noundef` when the function requires a defined value. `--default-noundef`
only does this when you opt in; it is a contract, not an optimization hint.

Annotate functions with `memory(none)`, `memory(read)`,
`memory(argmem: readwrite)`, `noreturn`, and `nounwind` when they are true.
LLVM infers some of these, but it cannot infer them for external functions it
cannot analyze. `mustprogress` is never defaulted or inferred; write it only
when the forward-progress promise is intended.

Use fast-math flags only when the numerical permission is real. pllvm never
adds them implicitly; the compiler switch, file directive, function attribute,
and instruction flag levels are described in
[Attributes and Codegen Defaults](../language/attributes.md).

## Control flow and profiles

Keep a loop header's exiting branch as late as practical. If the header exits
before loop-invariant loads, LICM may not hoist them because it cannot prove
that speculation is safe. Emitting invariant work in the header even on a
rarely executed exiting path can be profitable.

Use a consistent comparison type when checking a value against a constant.
GVN removes redundant equalities even when the comparison type is inverted, but
it runs late; inconsistent forms can miss earlier optimization opportunities.

Add `!prof` metadata for statically known cold paths even when no dynamic
profile is available. It affects block placement and loop performance. For
full PGO workflows, see [Profile-Guided Optimization](profiling.md).

```llvm
br i1 %cold, label %slow, label %fast, !prof !0
!0 = !{!"branch_weights", i32 1, i32 1000}
```

For a call that can unwind, use `invoke` with an unwind destination containing
`unreachable` when abnormal termination is the only unwind behavior. If the
call neither returns normally nor needs unwind code in this function, a
`noreturn` call may express that more directly.

Avoid ordered and atomic memory operations unless the program needs them. They
are difficult to optimize. Avoid extremely wide integer types as well; several
passes have super-linear cost above a few thousand bits, and the generated code
is usually poor.

## Generated code

Templates, hygienic macros, and procedural macros do not add optimization
facts. If a template emits an `add`, the template body must write `nsw` when the
operation is guaranteed not to wrap; the caller cannot add the flag after
monomorphization. The same rule applies to attributes, metadata, alignment, and
fast-math flags in quoted or builder-generated instructions.

Quote and splice preserve the facts you write, not the facts you meant. A
procedural macro that creates `linkonce_odr` symbols must not let the
instantiating file's fast-math default change their code; set explicit flags in
the generated instructions.

## The pass pipeline

The standard `-O2` and `-O3` pipelines are tuned for C and C++, not for pllvm.
pllvm hands the verified module to clang, so the source language does not
select a custom pass order. Pass-order experiments, such as extra runs of
`LoopUnswitch` and `LICM` for guard-heavy code or `IRCE` for range checks, are
compiler and toolchain work, not source annotations.

A useful sanity check when changing the compiler is to run the optimized IR
through the `-O2` pipeline again. A noticeable improvement usually means the
pass order needs work.

## Optimization remarks

`pllvm compile` accepts clang's optimization-remark options and passes them to
the clang driver:

| Option | Meaning |
|---|---|
| `-Rpass=<regex>` | Report transformations performed by matching passes. |
| `-Rpass-missed=<regex>` | Report transformations that were not performed. |
| `-Rpass-analysis=<regex>` | Report the analysis behind a decision. |
| `-R<remark>` | Enable a named remark group. |
| `-fsave-optimization-record` | Write a YAML record named after the output (`loop.o` becomes `loop.opt.yaml`). |
| `-fsave-optimization-record=<format>` | Choose the YAML or bitstream record format. |
| `-foptimization-record-file=<file>` | Write the record to a specific file; implies `-fsave-optimization-record` with the default YAML format. |
| `-foptimization-record-passes=<regex>` | Restrict the record to matching passes; also implies saving a record. |
| `-fno-save-optimization-record` | Disable a previous record option. |
| `-fdiagnostics-show-hotness` | Include profile hotness in remarks. |
| `-fno-diagnostics-show-hotness` | Disable profile hotness in remarks. |

For example:

```sh
pllvm compile -O2 -Rpass=loop-vectorize -Rpass-missed=loop-vectorize loop.pll -o loop.o
pllvm compile -O2 -foptimization-record-file=loop.yaml loop.pll -o loop.o
```

Remarks are produced by the clang optimization pipeline, so they require an
object or assembly output (`-c`, `-S`, or the default). `--emit-llvm` and
`--emit-llvm-text` do not run that pipeline, so they produce neither remarks
nor an optimization record; use `opt` on the emitted IR when you need pass
remarks for IR output.

For an executable output, pllvm compiles each module separately and merges the
per-module records into one file named after the executable (`app` becomes
`app.opt.yaml`). With `--lto`, remarks and records come from the link-time
optimization step. Optimization remarks bypass `--cache-dir`, so a cached
module does not hide its remarks on a later build.

`pllvm build`, `run`, `test`, and `bench` accept the same remark and record
options and forward them to every package compiler invocation. Remark builds
bypass the package artifact cache for the same reason. Place these options
before a target name or `--` so the package tool does not treat them as program
arguments.

Remarks use the debug locations in the emitted IR. Add `-g` or
`-gline-tables-only` (`-gmlt`) to map them to `.pll` file, line, and column;
without a debug location clang prints `<unknown>:0:0`.

## Checklist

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
- Are raw memory accesses expressed with the byte type (`bN`)?
- Are library calls with an intrinsic counterpart written as the intrinsic?
- Are cold branches weighted with `!prof` when the fact is known?
- Do templates and macros emit all the flags and attributes they rely on?
