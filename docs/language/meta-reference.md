# Meta and Builder Reference

pllvm exposes a compile-time API through `@pllvm.*` functions. The same
interfaces are available from `meta` functions, procedural macros, and
constants. They run in the compiler and disappear from the emitted program.

The short names below are also registered with the `pllvm.meta.` prefix, so
`@pllvm.integer_type` and `@pllvm.meta.integer_type` are the same interface.
The prefix exists for code that wants to make the compile-time dependency
obvious; this page uses the short form.

## Calling convention

Builder calls use the normal call syntax, but the result prefix names the
handle kind rather than an LLVM type:

```llvm
$m = call module @pllvm.current_module()
$i32 = call type @pllvm.integer_type(i64 32)
$f = call function @pllvm.function($m, @f, $ft)
$bb = call block @pllvm.block($f, "entry")
$ip = call ip @pllvm.insertion_point_at_end($bb)
call void @pllvm.set_insertion_point($ip)
$v = call value @pllvm.add($a, $b)
```

The prefix is a label for the expected handle kind. The conventional labels
are `module`, `type`, `function`, `global`, `block`, `value`, `attribute`,
`metadata`, `alias`, and `ip` for insertion points. The builder still checks
the actual handle kind when a value is consumed. Instructions use the current
insertion point, so their calls do not take an insertion-point argument.

Builder calls cannot be nested in an argument position. Name the intermediate
handle first:

```llvm
$ip = call ip @pllvm.insertion_point_at_end($bb)
call void @pllvm.set_insertion_point($ip)
```

This keeps the data flow explicit and avoids a second expression grammar. A
builder call never produces a runtime call.

Handles are ordinary meta values. `$name` names a handle or meta value;
`%name` names a runtime SSA value; `@name` names a global symbol; `!name` names
metadata. Handles are valid until the object they refer to is erased.

## Handle kinds

The result prefix and argument names below use these meta value kinds:

| Kind | Meaning |
| --- | --- |
| `module` | The module being compiled. |
| `function` | A function handle. |
| `global` | A global variable handle. |
| `block` | A basic block handle. |
| `value` | An SSA value handle, including instruction results and constants. |
| `type` | A type handle. |
| `attribute` | An attribute handle. |
| `metadata` | A metadata node handle. |
| `debug` | A debug metadata node handle. |
| `alias` | An alias or ifunc handle. |
| `ip` | A saved insertion point. |
| `iN` | A compile-time integer. |
| `float` | A compile-time floating-point value. |
| `str` | A string. |
| `symbol` | A symbol name. |
| `list` | A list of handles. |

Only `value` handles become runtime SSA values. The other kinds are
compiler-side handles and disappear from the emitted module.

## Meta function bodies

A `meta define` body is a compiler-side JIT function. It uses LLVM IR syntax
with `%` SSA values and labels. The meta compiler accepts the full LLVM
instruction set:

- Arithmetic, comparisons, selection, casts, aggregates, vectors, and
  `getelementptr`.
- Memory operations: `alloca`, `load`, `store`, `fence`, `cmpxchg`, and
  `atomicrmw`.
- Control flow: `br`, `switch`, `indirectbr`, `invoke`, `callbr`, `ret`,
  `unreachable`, `resume`, and the exception-handling pad instructions.
- `phi`, `freeze`, `fneg`, and `va_arg`.
- Calls to other meta functions, LLVM intrinsics, and builder interfaces.

The meta ABI keeps compiler objects, strings, lists, and handles boxed while a
meta function runs. Ordinary instruction operands are the declared meta values;
atomic instructions update a compiler-side slot, exception handling maps a
compiler error to a landing-pad string value, and `blockaddress` names a block
in the enclosing meta function. `va_arg` reads arguments after the named
parameters of a variadic `meta define`. Intrinsic arguments must be scalars or
pointers produced by `alloca` or a pointer cast; aggregate arguments and
extended-precision floating-point values are not part of the meta intrinsic
ABI. Builder intrinsics that inspect or emit target IR remain builder calls and
are available only where IR construction is allowed. `meta if` is a module-item
conditional, not a runtime branch.

Meta functions are compiled into the compiler process. Their instructions never
appear in the emitted program.

A switch over a meta integer uses the normal LLVM syntax:

```llvm
meta define i64 @pick(i64 %x) {
entry:
  switch i64 %x, label %default [
    i64 0, label %zero
    i64 -1, label %negative
  ]
zero:
  ret i64 10
negative:
  ret i64 12
default:
  ret i64 13
}
```

Atomics, varargs, and exception handling use their normal LLVM syntax:

```llvm
meta define i64 @sum_first(i64 %first, ...) {
entry:
  %slot = alloca i64
  store i64 10, ptr %slot
  %old = atomicrmw add ptr %slot, i64 5 seq_cst
  %ap = alloca ptr
  call void @llvm.va_start(ptr %ap)
  %extra = va_arg ptr %ap, i64
  call void @llvm.va_end(ptr %ap)
  %sum = add i64 %old, %extra
  ret i64 %sum
}
```

`invoke` branches to its unwind destination when a called meta function reports
an error. The unwind block receives the message through `landingpad`; `resume`
propagates it. `blockaddress(@name, %block)` addresses a block of the enclosing
meta function and is consumed by `indirectbr`. A `callbr` may use an inline asm
callee with the usual label constraints.

LLVM intrinsics keep their normal spelling:

```llvm
meta define i64 @trailing_zeros(i64 %x) {
entry:
  %r = call i64 @llvm.cttz.i64(i64 %x, i1 false)
  ret i64 %r
}
```

## Configuration and target queries

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.cfg(str $name)` | `i1` | Whether a configuration key is enabled. |
| `@pllvm.cfg_value(str $name)` | `str` | Configuration value, or an empty string. |
| `@pllvm.llvm_version()` | `i64` | LLVM major version. |
| `@pllvm.llvm_version_full()` | `str` | Full LLVM version string. |
| `@pllvm.llvm_version_at_least(i64 $version)` | `i1` | Version comparison. |
| `@pllvm.target_triple()` | `str` | Target triple. |
| `@pllvm.target_arch()` | `str` | Target architecture. |
| `@pllvm.target_os()` | `str` | Target operating system. |
| `@pllvm.target_env()` | `str` | Target environment. |
| `@pllvm.target_pointer_width()` | `i64` | Pointer width in bits. |
| `@pllvm.target_cpu()` | `str` | Configured target CPU. |
| `@pllvm.target_feature(str $name)` | `i1` | Whether a target feature is enabled. |
| `@pllvm.target_arch_is(str $arch)` | `i1` | Whether the target architecture matches. |
| `@pllvm.target_os_is(str $os)` | `i1` | Whether the target OS matches. |
| `@pllvm.target_env_is(str $env)` | `i1` | Whether the target environment matches. |
| `@pllvm.feature(str $name)` | `i1` | Whether a package feature is enabled. |
| `@pllvm.str_eq(str $a, str $b)` | `i1` | Compile-time string comparison. |
| `@pllvm.str_concat(str $a, str $b)` | `str` | Compile-time string concatenation. |
| `@pllvm.int_to_str(i64 $value)` | `str` | Decimal integer formatting. |

`target_arch` and `target_os` use Rust's names, for example `aarch64` and
`macos` on Apple Silicon.

These are pure and may be called from `meta` functions. The remaining builder
interfaces are available only where IR construction is allowed: procedural
macros and builder-backed meta code.

## Types

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.void_type()` | `type` | `void`. |
| `@pllvm.integer_type(i64 $bits)` | `type` | Integer of `$bits` bits. |
| `@pllvm.byte_type(i64 $bits)` | `type` | Byte type of `$bits` bits. |
| `@pllvm.float_type(i64 $kind)` | `type` | `$kind` is the `FloatKind` number. |
| `@pllvm.label_type()` | `type` | `label`. |
| `@pllvm.token_type()` | `type` | `token`. |
| `@pllvm.metadata_type()` | `type` | `metadata`. |
| `@pllvm.pointer_type([i64 $address_space])` | `type` | Pointer type. |
| `@pllvm.array_type(type $element, i64 $count)` | `type` | Array type. |
| `@pllvm.vector_type(type $element, i64 $count [, i64 $scalable])` | `type` | Vector type. |
| `@pllvm.struct_type(list $fields, i64 $packed)` | `type` | Literal struct type. |
| `@pllvm.struct_type_named(list $fields, i64 $packed, str $name)` | `type` | Named struct type. |
| `@pllvm.function_type(type $result, list $params, i64 $vararg)` | `type` | Function type. |
| `@pllvm.target_ext_type(symbol $name [, list $types [, list $integers]])` | `type` | Target extension type. |
| `@pllvm.x86_amx_type()` | `type` | `x86_amx`. |

The `FloatKind` numbers are 0 `half`, 1 `bfloat`, 2 `float`, 3 `double`,
4 `x86_fp80`, 5 `fp128`, and 6 `ppc_fp128`. `$packed` and `$scalable` are
nonzero for true.

## Constants and values

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.constant_int(type $type [, i64 $value])` | `value` | Integer constant, default zero. |
| `@pllvm.constant_zero(type $type)` | `value` | Zero constant. |
| `@pllvm.constant_apint(type $type, symbol $hex)` | `value` | APInt from hexadecimal text. |
| `@pllvm.constant_float_bits(type $type, i64 $bits [, i64 $width])` | `value` | Floating constant from raw bits. |
| `@pllvm.undef(type $type)` | `value` | `undef`. |
| `@pllvm.poison(type $type)` | `value` | `poison`. |

## Modules, functions, globals, and blocks

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.current_module()` | `module` | Module being compiled. |
| `@pllvm.current_function()` | `function` | Function containing the invocation. |
| `@pllvm.current_block()` | `block` | Block containing the invocation. |
| `@pllvm.function(module $module, symbol $name, type $type [, i64 $linkage [, i64 $address_space]])` | `function` | Create a function. |
| `@pllvm.global(module $module, symbol $name, type $type [, i64 $linkage [, i64 $address_space [, i64 $constant [, value $initializer [, i64 $declaration]]]]])` | `global` | Create a global. |
| `@pllvm.block(function $function, str $name)` | `block` | Append a block. |
| `@pllvm.param(block $block, type $type [, str $name])` | `value` | Append a function parameter. |
| `@pllvm.alias([module $module,] symbol $name, type $type, global, function, or value $target)` | `alias` | Create an alias. |
| `@pllvm.ifunc([module $module,] symbol $name, type $type, global, function, or value $target)` | `alias` | Create an ifunc. |

`@pllvm.function` creates a declaration. Add a block with `@pllvm.block` to
make it a definition. `@pllvm.global` creates a zero-initialized global unless
an initializer is supplied. The optional `$declaration` flag marks a
declaration and clears the initializer. Linkage numbers are listed in
[Function properties](#function-properties).

## Queries

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.function_count()` | `i64` | Number of functions. |
| `@pllvm.global_count()` | `i64` | Number of globals. |
| `@pllvm.module_function(i64 $index)` | `function` | Function by index. |
| `@pllvm.module_global(i64 $index)` | `global` | Global by index. |
| `@pllvm.function_name(function $function)` | `str` | Function name. |
| `@pllvm.global_name(global $global)` | `str` | Global name. |
| `@pllvm.lookup_function(symbol $symbol)` | `function` | Look up a function. |
| `@pllvm.lookup_global(symbol $symbol)` | `global` | Look up a global. |
| `@pllvm.function_param_count(function $function)` | `i64` | Parameter count. |
| `@pllvm.function_block_count(function $function)` | `i64` | Block count. |
| `@pllvm.block_instruction_count(block $block)` | `i64` | Instruction count. |
| `@pllvm.instruction_operand_count(value $value)` | `i64` | Operand count. |
| `@pllvm.value_use_count(value $value)` | `i64` | Number of uses. |
| `@pllvm.function_param(function $function, i64 $index)` | `value` | Parameter by index. |
| `@pllvm.function_block(function $function, i64 $index)` | `block` | Block by index. |
| `@pllvm.block_instruction(block $block, i64 $index)` | `value` | Instruction by index. |
| `@pllvm.instruction_operand(value $value, i64 $index)` | `value` | Operand by index. |
| `@pllvm.value_use(value $value, i64 $index)` | `value` | User instruction by index. |
| `@pllvm.instruction_opcode(value $value)` | `i64` | Opcode number. |
| `@pllvm.instruction_flags(value $value)` | `i64` | Instruction flag mask. |
| `@pllvm.instruction_result_type(value $value)` | `type` | Result type. |
| `@pllvm.function_attr_count(function $function)` | `i64` | Function attribute count. |
| `@pllvm.return_attr_count(function $function)` | `i64` | Return attribute count. |
| `@pllvm.param_attr_count(function $function, i64 $parameter)` | `i64` | Parameter attribute count. |
| `@pllvm.global_attr_count(global $global)` | `i64` | Global attribute count. |
| `@pllvm.function_attr(function $function, i64 $index)` | `attribute` | Function attribute. |
| `@pllvm.return_attr(function $function, i64 $index)` | `attribute` | Return attribute. |
| `@pllvm.param_attr(function $function, i64 $parameter, i64 $index)` | `attribute` | Parameter attribute. |
| `@pllvm.global_attr(global $global, i64 $index)` | `attribute` | Global attribute. |

`@pllvm.function_param_count` returns the count including parameters with
names; `@pllvm.value_use_count` counts operands in instructions, not metadata
uses.

```llvm
$params = call i64 @pllvm.function_param_count($f)
$blocks = call i64 @pllvm.function_block_count($f)
$first = call value @pllvm.function_param($f, i64 0)
```

## Insertion points and names

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.current_insertion_point()` | `ip` | Save the current point. |
| `@pllvm.insertion_point_at_end(block $block)` | `ip` | Point at the end of a block. |
| `@pllvm.insertion_point_before(value $instruction)` | `ip` | Point before an instruction. |
| `@pllvm.set_insertion_point(ip $point)` | `void` | Make a point current. |
| `@pllvm.split_block()` | `block` | Split at the current point and return the continuation. |
| `@pllvm.set_name(value $value, symbol $name)` | `void` | Attach an SSA name to a generated instruction. |

Save and restore a point around a temporary insertion:

```llvm
$saved = call ip @pllvm.current_insertion_point()
$then_ip = call ip @pllvm.insertion_point_at_end($then)
call void @pllvm.set_insertion_point($then_ip)
; emit into $then
call void @pllvm.set_insertion_point($saved)
```

## Instructions

All instruction constructors use the current insertion point. Call
`@pllvm.set_insertion_point` first. Operands are meta handles; the result is a
`value` handle, or `void` for terminators. The constructor appends one
instruction at the current point.

The insertion point is implicit; do not pass an `ip` argument. The signatures
below show only the arguments written by the macro author.

### Flag masks

Instruction flag arguments are an `i64` bitmask:

| Bit | Name | Meaning |
| --- | --- | --- |
| 1 | `nuw` | No unsigned wrap. |
| 2 | `nsw` | No signed wrap. |
| 4 | `exact` | Exact division or shift. |
| 8 | `inbounds` | In-bounds GEP. |
| 16 | `volatile` | Volatile memory access. |
| 32 | `atomic` | Atomic memory access. |
| 64 | `inalloca` | In-alloca allocation. |
| 256 | `swifterror` | Swift error value. |
| 512 | `nusw` | No unsigned signed wrap. |
| 1024 | `nneg` | Non-negative result. |
| 2048 | `disjoint` | Disjoint OR. |
| 4096 | `samesign` | Same-sign comparison. |
| 8192 | `elementwise` | Elementwise atomic access. |

Combine bits with bitwise OR. Do not pass a bit that is not listed for the
specific instruction.

### Integer and floating-point arithmetic

```llvm
$result = call value @pllvm.<op>(value $lhs, value $rhs [, i64 $flags])
$result = call value @pllvm.fneg(value $operand [, i64 $flags])
```

- `$lhs`, `$rhs`, `$operand`: value handles. Both operands must have the same
  type; the result has that type.
- `$flags`: optional integer bitmask. Combine flags with bitwise OR; for
  example, `nuw` and `nsw` together are `1 | 2 = 3`. Only the bits listed for
  the opcode are defined. Omit it when the opcode has no flags.

| Intrinsic | Operands | Defined flag bits |
| --- | --- | --- |
| `@pllvm.add`, `@pllvm.sub`, `@pllvm.mul`, `@pllvm.shl` | two integer values | `nuw` (1), `nsw` (2) |
| `@pllvm.udiv`, `@pllvm.sdiv`, `@pllvm.lshr`, `@pllvm.ashr` | two integer values | `exact` (4) |
| `@pllvm.urem`, `@pllvm.srem`, `@pllvm.and`, `@pllvm.xor` | two integer values | none |
| `@pllvm.or` | two integer values | `disjoint` (2048) |
| `@pllvm.fadd`, `@pllvm.fsub`, `@pllvm.fmul`, `@pllvm.fdiv`, `@pllvm.frem` | two floating-point values | none exposed |
| `@pllvm.fneg` | one floating-point value | none exposed |

Example:

```llvm
$lhs = call value @pllvm.param($bb, i32, "a")
$rhs = call value @pllvm.param($bb, i32, "b")
$sum = call value @pllvm.add($lhs, $rhs)
$wrapped = call value @pllvm.add($lhs, $rhs, i64 1) ; nuw
$both = call value @pllvm.add($lhs, $rhs, i64 3)    ; nuw nsw
```

### Comparisons

```llvm
$result = call value @pllvm.icmp(symbol|str|i64 $predicate,
                                 value $lhs, value $rhs [, i64 $flags])
$result = call value @pllvm.fcmp(symbol|str|i64 $predicate,
                                 value $lhs, value $rhs)
```

`$predicate` can be a symbol (`@eq`), a quoted string (`"eq"`), or the integer
encoding. A bare identifier is parsed as a type and is not accepted. `icmp`
accepts `eq` 0, `ne` 1, `ugt` 2, `uge` 3, `ult` 4, `ule` 5, `sgt` 6, `sge` 7,
`slt` 8, and `sle` 9. `fcmp` accepts `false` 10, `oeq` 11, `ogt` 12, `oge` 13,
`olt` 14, `ole` 15, `one` 16, `ord` 17, `ueq` 18, `ugt` 19, `uge` 20, `ult`
21, `ule` 22, `une` 23, `uno` 24, and `true` 25.

The result is an `i1` value. `icmp` accepts the `samesign` flag (4096); `fcmp`
has no builder flag bits in this interface.

```llvm
$set = call value @pllvm.or($lhs, $rhs, i64 2048) ; disjoint
$cmp = call value @pllvm.icmp(@eq, $lhs, $rhs, i64 4096) ; samesign
```

### Select and phi

```llvm
$result = call value @pllvm.select(value $condition, value $true_value,
                                   value $false_value [, i64 $flags])
$result = call value @pllvm.phi(type $result_type,
                                value $incoming_value, block $incoming_block, ...)
```

`@pllvm.select` requires an `i1` condition and two values of the same type;
the result has that type. It accepts an optional flag mask, but no flag bits
are currently defined for this constructor. `@pllvm.phi` takes the result type
followed by `value`/`block` pairs; every incoming block must be a predecessor
of the block containing the phi.

### Control flow

```llvm
call void @pllvm.br(block $target)
call void @pllvm.cond_br(value $condition, block $true_target,
                         block $false_target)
call void @pllvm.switch(value $condition, block $default_target,
                        value $case_value, block $case_target, ...)
call void @pllvm.indirectbr(value $address, block $target, ...)
call void @pllvm.ret([value $value])
call void @pllvm.resume(value $value)
call void @pllvm.unreachable()
```

`@pllvm.switch` takes case pairs after the default target. `@pllvm.indirectbr`
takes the address followed by the destination blocks. `@pllvm.ret` takes no
value when the enclosing function returns `void`.

### Memory and addressing

```llvm
$result = call value @pllvm.alloca(type $allocated_type
                                   [, value $count]
                                   [, i64 $address_space]
                                   [, i64 $flags]
                                   [, i64 $alignment])
$result = call value @pllvm.load(type $loaded_type, value $pointer
                                 [, i64 $flags]
                                 [, i64 $alignment]
                                 [, i64 $ordering]
                                 [, i64 $scope])
call void @pllvm.store(value $value, value $pointer
                       [, i64 $flags]
                       [, i64 $alignment]
                       [, i64 $ordering]
                       [, i64 $scope])
$result = call value @pllvm.getelementptr(type $source_type, value $pointer,
                                          value $index, ... [, i64 $flags])
$result = call value @pllvm.gep(type $source_type, value $pointer,
                                value $index, ... [, i64 $flags])
$result = call value @pllvm.va_arg(value $pointer, type $result_type)
```

- `alloca` flags: `inalloca` (64), `swifterror` (256). The alignment is a
  positive power of two.
- `load` and `store` flags: `volatile` (16), `atomic` (32), `elementwise`
  (8192). The ordering is 1 `unordered`, 2 `monotonic`, 4 `acquire`,
  5 `release`, 6 `acq_rel`, or 7 `seq_cst`; it defaults to 7. The scope is a
  sync-scope name.
- `getelementptr` flags: `nuw` (1), `nusw` (512), `inbounds` (8).
- `va_arg` returns a value of `$result_type`.

### Aggregates, vectors, and casts

```llvm
$result = call value @pllvm.extractvalue(value $aggregate, i64 $index, ...)
$result = call value @pllvm.insertvalue(value $aggregate, value $element,
                                        i64 $index, ...)
$result = call value @pllvm.extractelement(value $vector, value $index)
$result = call value @pllvm.insertelement(value $vector, value $element,
                                          value $index)
$result = call value @pllvm.shufflevector(value $first, value $second,
                                          value $mask)
$result = call value @pllvm.trunc(value $value, type $target_type)
$result = call value @pllvm.zext(value $value, type $target_type)
$result = call value @pllvm.sext(value $value, type $target_type)
$result = call value @pllvm.fptrunc(value $value, type $target_type)
$result = call value @pllvm.fpext(value $value, type $target_type)
$result = call value @pllvm.fptoui(value $value, type $target_type)
$result = call value @pllvm.fptosi(value $value, type $target_type)
$result = call value @pllvm.uitofp(value $value, type $target_type)
$result = call value @pllvm.sitofp(value $value, type $target_type)
$result = call value @pllvm.ptrtoint(value $value, type $target_type)
$result = call value @pllvm.ptrtoaddr(value $value, type $target_type)
$result = call value @pllvm.inttoptr(value $value, type $target_type)
$result = call value @pllvm.bitcast(value $value, type $target_type)
$result = call value @pllvm.addrspacecast(value $value, type $target_type)
$result = call value @pllvm.freeze(value $value)
```

Every cast takes one source value and the target type. `trunc` accepts `nuw`
(1) and `nsw` (2); `zext` and `uitofp` accept `nneg` (1024). The other casts
have no builder flag bits.

`extractvalue` and `insertvalue` take one or more constant indices.
`extractelement` and `insertelement` take a vector and an index value.
`shufflevector` takes two vectors and a mask vector.

### Calls

```llvm
$result = call value @pllvm.call(value $callee, type $return_type,
                                 value $argument, ...
                                 [, i64 $flags]
                                 [, i64 $calling_convention]
                                 [, block $destination, ...])
$result = call value @pllvm.invoke(value $callee, type $return_type,
                                   value $argument, ...
                                   [, i64 $flags]
                                   [, i64 $calling_convention]
                                   [, block $normal, block $unwind])
$result = call value @pllvm.callbr(value $callee, type $return_type,
                                   value $argument, ...
                                   [, i64 $flags]
                                   [, i64 $calling_convention]
                                   [, block $destination, ...])
```

`$callee` is a value handle for a function pointer. The builder derives the
call-site function type from the argument values. `invoke` and `callbr` append
their destination blocks. The calling convention is the LLVM enum value.

### Generic instruction

```llvm
$result = call value @pllvm.instruction(symbol $opcode, list $operands,
                                        type $result_type
                                        [, list $indices]
                                        [, i64 $flags]
                                        [, i64 $predicate]
                                        [, i64 $alignment]
                                        [, i64 $extra0]
                                        [, i64 $extra1]
                                        [, i64 $extra2]
                                        [, i64 $fast_math])
```

This is the escape hatch for instructions without a named constructor. The
opcode is an LLVM opcode spelling; operands are a list of value handles. Most
macros should use the named constructor instead.

## Attributes

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.attribute_enum(symbol $name)` | `attribute` | Enum attribute. |
| `@pllvm.attribute_string(symbol $name, str $value)` | `attribute` | String attribute. |
| `@pllvm.attribute_int(symbol $name [, i64 $value])` | `attribute` | Integer attribute. |
| `@pllvm.attribute_type(symbol $name [, type $type])` | `attribute` | Type attribute. |
| `@pllvm.attribute_memory([i64 $mask])` | `attribute` | Memory attribute. |
| `@pllvm.attribute_captures([i64 $other [, i64 $ret]])` | `attribute` | Captures attribute. |
| `@pllvm.attribute_allocsize(i64 $size [, i64 $count])` | `attribute` | Allocsize attribute. |
| `@pllvm.attribute_vscale_range(i64 $min [, i64 $max])` | `attribute` | VScale range attribute. |
| `@pllvm.attribute_range(i64 $start, i64 $end)` | `attribute` | Range attribute. |
| `@pllvm.attribute_dead_on_return()` | `attribute` | Dead-on-return attribute. |
| `@pllvm.attribute_allockind(symbol $kind)` | `attribute` | Alloc-kind attribute. |
| `@pllvm.attribute_initializes(symbol $value)` | `attribute` | Initializes attribute. |
| `@pllvm.attribute_denormal(symbol $name, symbol $value)` | `attribute` | Denormal-mode attribute. |
| `@pllvm.add_function_attr(function $function, attribute $attribute)` | `void` | Attach a function attribute. |
| `@pllvm.add_return_attr(function $function, attribute $attribute)` | `void` | Attach a return attribute. |
| `@pllvm.add_param_attr(function $function, i64 $parameter, attribute $attribute)` | `void` | Attach a parameter attribute. |
| `@pllvm.add_global_attr(global $global, attribute $attribute)` | `void` | Attach a global attribute. |
| `@pllvm.add_call_site_attr(value $call, attribute $attribute)` | `void` | Attach a call-site attribute. |
| `@pllvm.add_operand_bundle(value $call, symbol or str $name, list $inputs)` | `void` | Add an operand bundle. |

`attribute_int` recognizes the names `align`, `stackalign`,
`dereferenceable`, `dereferenceable_or_null`, `allocsize`, `nofpclass`,
`uwtable`, and `memory`; other names produce an integer attribute.
`attribute_type` recognizes `byval`, `byref`, `sret`, `preallocated`,
`inalloca`, `elementtype`, and `initializes`, and otherwise produces a generic
type attribute.

`attribute_allockind` accepts the LLVM allocation-kind names, such as
`alloc`, `realloc`, `free`, and `uninitialized`. `add_module_flag` uses the
LLVM module-flag behavior numbers: 0 `error`, 1 `warning`, 2 `require`,
3 `override`, 4 `append`, 5 `append_unique`, 6 `max`, and 7 `min`.

## Metadata

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.metadata_string(str $value)` | `metadata` | String node. |
| `@pllvm.metadata_int(i64 $value)` | `metadata` | 32-bit integer node. |
| `@pllvm.metadata_int_width(i64 $width [, i64 $value])` | `metadata` | Integer node with a chosen width. |
| `@pllvm.metadata_float(float $value)` | `metadata` | Floating-point node. |
| `@pllvm.metadata_node(list $operands)` | `metadata` | Tuple node. |
| `@pllvm.metadata_distinct_node(list $operands)` | `metadata` | Distinct tuple node. |
| `@pllvm.metadata_null()` | `metadata` | Null node. |
| `@pllvm.metadata_global(symbol $symbol)` | `metadata` | Global reference node. |
| `@pllvm.named_metadata(symbol or str $name, list $operands)` | `metadata` | Named metadata node. |
| `@pllvm.attach_metadata(function, global, alias, or value $target, symbol or str $kind, metadata $node)` | `void` | Attach metadata. |
| `@pllvm.add_module_flag(metadata $node, symbol or str $name, i64 $behavior)` | `void` | Add a module flag. |
| `@pllvm.metadata_kind(metadata $node)` | `i64` | Metadata kind number. |
| `@pllvm.metadata_operand_count(metadata $node)` | `i64` | Operand count. |
| `@pllvm.metadata_operand(metadata $node, i64 $index)` | `metadata` | Operand by index. |
| `@pllvm.metadata_string_value(metadata $node)` | `str` | String value. |
| `@pllvm.metadata_int_value(metadata $node)` | `i64` | Integer value. |

## Debug information

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.di_file(str $name, str $directory)` | `debug` | File. |
| `@pllvm.di_compile_unit(debug $file, str $producer, i64 $language, i64 $optimized, str $flags, i64 $runtime_version, i64 $emission_kind)` | `debug` | Compile unit. |
| `@pllvm.di_basic_type(str $name, i64 $size_in_bits, i64 $encoding, i64 $flags)` | `debug` | Basic type. |
| `@pllvm.di_subroutine_type(list $types, i64 $flags)` | `debug` | Subroutine type. |
| `@pllvm.di_composite_type(i64 $tag, debug $scope, str $name, debug $file, i64 $line, i64 $size_in_bits, i64 $align_in_bits, i64 $flags, list $elements)` | `debug` | Composite type. |
| `@pllvm.di_member_type(debug $scope, str $name, debug $file, i64 $line, i64 $size_in_bits, i64 $align_in_bits, i64 $offset_in_bits, i64 $flags, debug $type)` | `debug` | Member type. |
| `@pllvm.di_derived_type(i64 $tag, debug $base, str $name, debug $file, i64 $line, i64 $size_in_bits, i64 $align_in_bits, i64 $flags, debug $scope)` | `debug` | Derived type. |
| `@pllvm.di_subprogram(debug $scope, str $name, str $linkage_name, debug $file, i64 $line, debug $type, i64 $reserved, i64 $flags, i64 $subprogram_flags)` | `debug` | Subprogram. |
| `@pllvm.di_location(i64 $line, i64 $column, debug $scope, debug $inlined_at)` | `debug` | Source location. |
| `@pllvm.di_lexical_block(debug $scope, debug $file, i64 $line, i64 $column)` | `debug` | Lexical block. |
| `@pllvm.di_local_variable(debug $scope, str $name, debug $file, i64 $line, debug $type, i64 $arg_number, i64 $flags)` | `debug` | Local variable. |
| `@pllvm.attach_debug_location(value $instruction, debug $location)` | `void` | Attach a debug location. |
| `@pllvm.attach_subprogram(function $function, debug $subprogram)` | `void` | Attach a subprogram. |
| `@pllvm.finalize_debug_info()` | `void` | Finalize debug metadata. |

The debug constructors mirror LLVM `DI*` metadata nodes. The `tag`, `encoding`,
`flags`, and `language` arguments use the LLVM DWARF constants. `di_subprogram`
reserves its seventh argument; pass `0` there.

## Property setters

All setters take the entity handle first and return `void`. Enum-valued setters
validate their range and report a builder error on failure.

### Function properties

```llvm
call void @pllvm.set_function_linkage(function $function, i64 $linkage)
call void @pllvm.set_function_visibility(function $function, i64 $visibility)
call void @pllvm.set_function_calling_conv(function $function, i64 $cc)
call void @pllvm.set_function_dso_local(function $function, i64 $value)
call void @pllvm.set_function_unnamed_addr(function $function, i64 $kind)
call void @pllvm.set_function_alignment(function $function, i64 $bytes)
call void @pllvm.set_function_preferred_alignment(function $function,
                                                  i64 $bytes)
call void @pllvm.set_function_section(function $function, symbol|str $name)
call void @pllvm.set_function_comdat(function $function, symbol|str $name)
call void @pllvm.set_function_partition(function $function, symbol|str $name)
call void @pllvm.set_function_dll_storage(function $function, i64 $storage)
call void @pllvm.set_function_gc(function $function, symbol|str $name)
call void @pllvm.set_function_personality(function $function,
                                          symbol|str $name)
call void @pllvm.set_function_target_cpu(function $function, symbol|str $cpu)
call void @pllvm.set_function_target_features(function $function,
                                              symbol|str $features)
call void @pllvm.set_function_tune_cpu(function $function, symbol|str $cpu)
call void @pllvm.set_function_prefix_data(function $function, value $constant)
call void @pllvm.set_function_prologue_data(function $function,
                                            value $constant)
```

`$linkage` is 0 `external`, 1 `available_externally`, 2 `linkonce_any`,
3 `linkonce_odr`, 4 `weak_any`, 5 `weak_odr`, 6 `appending`, 7 `internal`,
8 `private`, 9 `external_weak`, or 10 `common`.

`$visibility` is 0 `default`, 1 `hidden`, or 2 `protected`. `$storage` is
0 `default`, 1 `import`, or 2 `export`. `$kind` is 0 `none`, 1 `unnamed_addr`,
or 2 `local_unnamed_addr`. `$cc` is the LLVM calling-convention number
(`C` 0, `Fast` 8, `Cold` 9, `GHC` 10, `HiPE` 11, `AnyReg` 13, `PreserveMost`
14, `PreserveAll` 15, `Swift` 16, `CXX_FAST_TLS` 17, `Tail` 18, `CFGuard` 19,
`SwiftTail` 20, `PreserveNone` 21). The alignment setters require a non-zero
power of two.

### Global properties

```llvm
call void @pllvm.set_global_linkage(global $global, i64 $linkage)
call void @pllvm.set_global_visibility(global $global, i64 $visibility)
call void @pllvm.set_global_thread_local(global $global, i64 $is_thread_local
                                         [, i64 $tls_model])
call void @pllvm.set_global_dso_local(global $global, i64 $value)
call void @pllvm.set_global_unnamed_addr(global $global, i64 $kind)
call void @pllvm.set_global_alignment(global $global, i64 $bytes)
call void @pllvm.set_global_section(global $global, symbol|str $name)
call void @pllvm.set_global_comdat(global $global, symbol|str $name)
call void @pllvm.set_global_partition(global $global, symbol|str $name)
call void @pllvm.set_global_dll_storage(global $global, i64 $storage)
call void @pllvm.set_global_externally_initialized(global $global, i64 $value)
call void @pllvm.set_global_initializer(global $global, value $constant)
```

`$tls_model` is 0 `general_dynamic`, 1 `local_dynamic`, 2 `initial_exec`, or
3 `local_exec`. The linkage, visibility, storage, and unnamed-address encodings
are the same as for functions. `$constant` must be a constant value handle.

### Alias properties

```llvm
call void @pllvm.set_alias_linkage(alias $alias, i64 $linkage)
call void @pllvm.set_alias_visibility(alias $alias, i64 $visibility)
call void @pllvm.set_alias_dso_local(alias $alias, i64 $value)
call void @pllvm.set_alias_unnamed_addr(alias $alias, i64 $kind)
call void @pllvm.set_alias_partition(alias $alias, symbol|str $name)
call void @pllvm.set_alias_thread_local(alias $alias, i64 $is_thread_local
                                        [, i64 $tls_model])
```

## Errors and verification

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.error(str $message)` | `void` | Report a compile-time error. |
| `@pllvm.meta.error(str $message)` | `void` | Meta-level error. |
| `@pllvm.meta.warning(str $message)` | `void` | Meta-level warning. |
| `@pllvm.is_valid(value or handle $handle)` | `i64` | `1` when the handle is valid. |
| `@pllvm.last_error()` | `str` | Last builder error. |
| `@pllvm.clear_error()` | `i64` | Clear the stored error. |
| `@pllvm.verify_module()` | `i64` | `1` when the module verifies. |
| `@pllvm.erase_function(function $function)` | `void` | Erase a function. |
| `@pllvm.erase_instruction(value $instruction)` | `void` | Erase an instruction. |
| `@pllvm.erase_block(block $block)` | `void` | Erase a block. |
| `@pllvm.erase_global(global $global)` | `void` | Erase a global. |
| `@pllvm.erase_metadata(metadata $metadata)` | `void` | Erase metadata. |
| `@pllvm.erase_named_metadata(metadata $metadata)` | `void` | Erase named metadata. |
| `@pllvm.replace_all_uses(value $value, value $replacement)` | `void` | Replace all uses of a value. |

A common verification guard:

```llvm
$ok = call i64 @pllvm.verify_module()
%valid = icmp eq i64 $ok, 1
call void @pllvm.meta.require_true(%valid)
```

## Reflection

These are spelled `@pllvm.meta.*` and are available in pure meta functions.

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.meta.type_size(type $type)` | `i64` | Size in bytes. |
| `@pllvm.meta.type_align(type $type)` | `i64` | ABI alignment in bytes. |
| `@pllvm.meta.type_is_void(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_integer(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_float(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_pointer(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_array(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_vector(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_struct(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.type_is_function(type $type)` | `i1` | Type predicate. |
| `@pllvm.meta.size_is(type $type, i64 $value)` | `i1` | Size comparison. |
| `@pllvm.meta.size_le(type $type, i64 $value)` | `i1` | Size comparison. |
| `@pllvm.meta.size_ge(type $type, i64 $value)` | `i1` | Size comparison. |
| `@pllvm.meta.align_is(type $type, i64 $value)` | `i1` | Alignment comparison. |
| `@pllvm.meta.align_le(type $type, i64 $value)` | `i1` | Alignment comparison. |
| `@pllvm.meta.align_ge(type $type, i64 $value)` | `i1` | Alignment comparison. |
| `@pllvm.meta.field_index_is(type $type, symbol or str $field, i64 $index)` | `i1` | Field check. |
| `@pllvm.meta.field_offset_is(type $type, symbol or str $field, i64 $offset)` | `i1` | Field check. |
| `@pllvm.meta.struct_field_count(type $type)` | `i64` | Struct field count. |
| `@pllvm.meta.array_length(type $type)` | `i64` | Array length. |
| `@pllvm.meta.function_param_count(type $type)` | `i64` | Function parameter count. |
| `@pllvm.meta.field_index(type $type, symbol or str $field)` | `i64` | Field index. |
| `@pllvm.meta.field_offset(type $type, symbol or str $field)` | `i64` | Field offset. |
| `@pllvm.meta.struct_field_type(type $type, i64 $index)` | `type` | Field type. |
| `@pllvm.meta.function_return_type(type $type)` | `type` | Function return type. |
| `@pllvm.meta.function_param_type(type $type, i64 $index)` | `type` | Function parameter type. |
| `@pllvm.meta.type_kind(type $type)` | `i64` | Type-kind number. |
| `@pllvm.meta.require_true(i1 $condition)` | `void` | Assert true. |
| `@pllvm.meta.require_false(i1 $condition)` | `void` | Assert false. |
| `@pllvm.meta.require_field_count(type $type, i64 $count)` | `void` | Assert struct shape. |
| `@pllvm.meta.require_array_length(type $type, i64 $count)` | `void` | Assert array shape. |
| `@pllvm.meta.require_param_count(type $type, i64 $count)` | `void` | Assert function shape. |
| `@pllvm.meta.require_type_size(type $type, i64 $size)` | `void` | Assert layout. |
| `@pllvm.meta.require_type_align(type $type, i64 $align)` | `void` | Assert layout. |
| `@pllvm.meta.error(str $message)` | `void` | Meta-level error. |
| `@pllvm.meta.warning(str $message)` | `void` | Meta-level warning. |

Reflection names return compile-time values and do not emit IR.

## Low-level ABI symbols

The JIT also binds builder and meta-value symbols for generated meta code. They
are implementation details of the ABI rather than the source-level surface
above; use them only when writing code against the C ABI. Their exact C
signatures are in `include/pllvm/IR/BuilderABI.h` and
`include/pllvm/Meta/ValueABI.h`. Each low-level symbol is also registered with
the `pllvm.meta.` prefix.

Additional builder symbols:

- `@pllvm.atomicrmw`, `@pllvm.cmpxchg`, `@pllvm.fence`, `@pllvm.cast`
- `@pllvm.instruction_metadata`, `@pllvm.indirect_br`
- `@pllvm.catch_pad`, `@pllvm.catch_ret`, `@pllvm.catch_switch`,
  `@pllvm.cleanup_pad`, `@pllvm.cleanup_ret`, `@pllvm.landing_pad`
- `@pllvm.extract_element`, `@pllvm.extract_value`, `@pllvm.insert_element`,
  `@pllvm.insert_value`, `@pllvm.shuffle_vector`
- `@pllvm.type_size`, `@pllvm.type_align`, `@pllvm.type_kind`,
  `@pllvm.struct_field_count`
- `@pllvm.constant_array`, `@pllvm.constant_block_address`,
  `@pllvm.constant_expr`, `@pllvm.constant_float`,
  `@pllvm.constant_inline_asm`, `@pllvm.constant_null`,
  `@pllvm.constant_string`, `@pllvm.constant_struct`,
  `@pllvm.constant_vector`
- `@pllvm.function_return`, `@pllvm.function_vararg`,
  `@pllvm.global_in_address_space`, `@pllvm.module_data_layout`,
  `@pllvm.module_triple`, `@pllvm.set_module_data_layout`,
  `@pllvm.set_current_builder`, `@pllvm.print`, `@pllvm.type_name`,
  `@pllvm.struct_field`, `@pllvm.array_element`, `@pllvm.array_length`
- `@pllvm.add_call_function_attr`, `@pllvm.add_call_return_attr`,
  `@pllvm.add_call_param_attr`, `@pllvm.attach_value_metadata`

Meta-value ABI:

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.value_integer(value)` | meta value | Box an integer. |
| `@pllvm.value_integer_width(bits, value)` | meta value | Box an integer with an explicit bit width. |
| `@pllvm.value_float(value)` | meta value | Box a float. |
| `@pllvm.value_string(text)` | meta value | Box a string. |
| `@pllvm.value_symbol(text)` | meta value | Box a symbol. |
| `@pllvm.value_list(elements)` | meta value | Box a list. |
| `@pllvm.value_aggregate(elements)` | meta value | Box an aggregate. |
| `@pllvm.value_handle(kind, handle)` | meta value | Box a handle. |
| `@pllvm.value_type(type)` | meta value | Box a type. |
| `@pllvm.value_code(fragment)` | meta value | Box a code fragment. |
| `@pllvm.value_kind(value)` | `i64` | Value-kind number. |
| `@pllvm.value_integer_data(value)` | `i64` | Integer payload. |
| `@pllvm.value_float_data(value)` | float | Float payload. |
| `@pllvm.value_text_data(value)` | pointer | Text payload. |
| `@pllvm.value_text_length(value)` | `i64` | Text length. |
| `@pllvm.value_element_count(value)` | `i64` | Element count. |
| `@pllvm.value_element(value, index)` | meta value | Element by index. |

Quote ABI:

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.quote_begin(template_id)` | quote | Begin a quote. |
| `@pllvm.quote_append(quote, kind, text, line)` | quote | Append a token. |
| `@pllvm.quote_splice(quote, value, line)` | quote | Append a splice. |
| `@pllvm.quote_merge(quote, fragment)` | quote | Merge a fragment. |
| `@pllvm.quote_merge_values(left, right)` | quote | Merge two values. |
| `@pllvm.quote_finish(quote)` | quote | Finish a quote. |
| `@pllvm.quote_size(quote)` | `i64` | Token count. |
| `@pllvm.quote_text(quote, index, buffer, capacity)` | `i64` | Copy token text. |

## Worked examples

### Meta configuration and control flow

`meta define` bodies use `%` SSA values and ordinary branches:

```llvm
meta define i64 @word_bits() {
entry:
  %bits = call i64 @pllvm.target_pointer_width()
  %is64 = icmp eq i64 %bits, 64
  br i1 %is64, label %wide, label %narrow
wide:
  ret i64 64
narrow:
  ret i64 32
}

const $WORD = i64 @word_bits()
```

`meta if` selects module items; it is not a runtime branch:

```llvm
meta if @pllvm.cfg("fast") {
define i32 @value() {
entry:
  ret i32 1
}
} else {
define i32 @value() {
entry:
  ret i32 0
}
}
```

### Reflection

```llvm
meta define i1 @pair_layout() {
entry:
  %size = call i64 @pllvm.meta.type_size(type { i32, i32 })
  %ok = icmp eq i64 %size, 8
  ret i1 %ok
}

static_assert @pair_layout(), "pair layout"
```

### Building a function

This macro creates a function, four blocks, parameters, an insertion point,
a comparison, a conditional branch, two subtractions, a phi, and a return:

```llvm
proc_macro define void @gen_absdiff() {
entry:
  $m = call module @pllvm.current_module()
  $i32 = call type @pllvm.integer_type(i64 32)
  $ft = call type @pllvm.function_type($i32, [$i32, $i32], i1 0)
  $f = call function @pllvm.function($m, @absdiff, $ft)
  $entry = call block @pllvm.block($f, "entry")
  $then = call block @pllvm.block($f, "then")
  $else = call block @pllvm.block($f, "else")
  $merge = call block @pllvm.block($f, "merge")
  $a = call value @pllvm.param($entry, $i32, "a")
  $b = call value @pllvm.param($entry, $i32, "b")
  $ip = call ip @pllvm.insertion_point_at_end($entry)
  call void @pllvm.set_insertion_point($ip)
  $cmp = call value @pllvm.icmp(@sgt, $a, $b)
  call void @pllvm.cond_br($cmp, $then, $else)
  $ip_then = call ip @pllvm.insertion_point_at_end($then)
  call void @pllvm.set_insertion_point($ip_then)
  $sub1 = call value @pllvm.sub($a, $b)
  call void @pllvm.br($merge)
  $ip_else = call ip @pllvm.insertion_point_at_end($else)
  call void @pllvm.set_insertion_point($ip_else)
  $sub2 = call value @pllvm.sub($b, $a)
  call void @pllvm.br($merge)
  $ip_merge = call ip @pllvm.insertion_point_at_end($merge)
  call void @pllvm.set_insertion_point($ip_merge)
  $phi = call value @pllvm.phi($i32, $sub1, $then, $sub2, $else)
  call void @pllvm.ret($phi)
  ret void
}

@gen_absdiff!()
```

### Attributes, metadata, and properties

```llvm
proc_macro define void @annotate() {
entry:
  $m = call module @pllvm.current_module()
  $i32 = call type @pllvm.integer_type(i64 32)
  $ft = call type @pllvm.function_type($i32, [], i1 0)
  $f = call function @pllvm.function($m, @annotated, $ft)
  $entry = call block @pllvm.block($f, "entry")
  $ip = call ip @pllvm.insertion_point_at_end($entry)
  call void @pllvm.set_insertion_point($ip)
  $zero = call value @pllvm.constant_zero($i32)
  call void @pllvm.ret($zero)

  $name = call metadata @pllvm.metadata_string("demo")
  $node = call metadata @pllvm.metadata_node([$name])
  call void @pllvm.attach_metadata($f, "annotation", $node)

  $noundef = call attribute @pllvm.attribute_enum("noundef")
  call void @pllvm.add_return_attr($f, $noundef)
  call void @pllvm.set_function_linkage($f, i64 7) ; internal
  ret void
}

@annotate!()
```

### Debug information

Debug metadata is emitted only when compiling with `-g`. A complete tested
example is in `test/CodeGen/meta-debug-wrappers.pll`: it builds a file, compile
unit, subroutine type, subprogram, and location, then attaches the subprogram
and location to a generated function and instruction.

## See also

- [Procedural macros](proc-macros.md) for the workflow and examples.
- [Types and constants](types.md) for type syntax and layout assertions.
- [LLVM Language Reference](https://llvm.org/docs/LangRef.html) for instruction
  and metadata semantics.
