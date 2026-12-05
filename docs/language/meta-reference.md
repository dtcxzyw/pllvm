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

A builder call may also appear directly in an argument position. The inner call
runs first and its handle is passed to the outer call:

```llvm
call void @pllvm.set_insertion_point(@pllvm.insertion_point_at_end($bb))
```

Naming the result is clearer when it is used more than once. Neither form
produces a runtime call.

Handles are ordinary meta values. `$name` names a handle or meta value;
`%name` names a runtime SSA value; `@name` names a global symbol; `!name` names
metadata. Handles are valid until the object they refer to is erased.

## Configuration and target queries

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.cfg(name)` | `i1` | Whether a configuration key is enabled. |
| `@pllvm.cfg_value(name)` | `str` | Configuration value, or an empty string. |
| `@pllvm.llvm_version()` | `i64` | LLVM major version. |
| `@pllvm.llvm_version_full()` | `str` | Full LLVM version string. |
| `@pllvm.llvm_version_at_least(version)` | `i1` | Version comparison. |
| `@pllvm.target_triple()` | `str` | Target triple. |
| `@pllvm.target_arch()` | `str` | Target architecture. |
| `@pllvm.target_os()` | `str` | Target operating system. |
| `@pllvm.target_env()` | `str` | Target environment. |
| `@pllvm.target_pointer_width()` | `i64` | Pointer width in bits. |
| `@pllvm.target_cpu()` | `str` | Configured target CPU. |
| `@pllvm.target_feature(name)` | `i1` | Whether a target feature is enabled. |
| `@pllvm.feature(name)` | `i1` | Whether a package feature is enabled. |
| `@pllvm.str_eq(a, b)` | `i1` | Compile-time string comparison. |
| `@pllvm.str_concat(a, b)` | `str` | Compile-time string concatenation. |
| `@pllvm.int_to_str(value)` | `str` | Decimal integer formatting. |

These are pure and may be called from `meta` functions. The remaining builder
interfaces are available only where IR construction is allowed: procedural
macros and builder-backed meta code.

## Types

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.void_type()` | `type` | `void`. |
| `@pllvm.integer_type(bits)` | `type` | Integer of `bits` bits. |
| `@pllvm.byte_type(bits)` | `type` | Byte type of `bits` bits. |
| `@pllvm.float_type(kind)` | `type` | `kind` follows `FloatKind` order. |
| `@pllvm.label_type()` | `type` | `label`. |
| `@pllvm.token_type()` | `type` | `token`. |
| `@pllvm.metadata_type()` | `type` | `metadata`. |
| `@pllvm.pointer_type([address_space])` | `type` | Pointer type. |
| `@pllvm.array_type(element, count)` | `type` | Array type. |
| `@pllvm.vector_type(element, count[, scalable])` | `type` | Vector type. |
| `@pllvm.struct_type(fields, packed)` | `type` | Literal struct type. |
| `@pllvm.struct_type_named(fields, packed, name)` | `type` | Named struct type. |
| `@pllvm.function_type(result, params, vararg)` | `type` | Function type. |
| `@pllvm.target_ext_type(name[, types[, integers]])` | `type` | Target extension type. |
| `@pllvm.x86_amx_type()` | `type` | `x86_amx`. |

## Constants and values

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.constant_int(type[, value])` | `value` | Integer constant, default zero. |
| `@pllvm.constant_zero(type)` | `value` | Zero constant. |
| `@pllvm.constant_apint(type, hex)` | `value` | APInt from hexadecimal text. |
| `@pllvm.constant_float_bits(type, bits[, width])` | `value` | Floating constant from raw bits. |
| `@pllvm.undef(type)` | `value` | `undef`. |
| `@pllvm.poison(type)` | `value` | `poison`. |

## Modules, functions, globals, and blocks

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.current_module()` | `module` | Module being compiled. |
| `@pllvm.current_function()` | `function` | Function containing the invocation. |
| `@pllvm.current_block()` | `block` | Block containing the invocation. |
| `@pllvm.function(module, symbol, type[, linkage[, address_space]])` | `function` | Create a function. |
| `@pllvm.global(module, symbol, type[, linkage[, address_space[, constant[, initializer[, declaration]]]]])` | `global` | Create a global. |
| `@pllvm.block(function, name)` | `block` | Append a block. |
| `@pllvm.param(block, type[, name])` | `value` | Append a function parameter. |
| `@pllvm.alias([module, ]symbol, type, target)` | `alias` | Create an alias. |
| `@pllvm.ifunc([module, ]symbol, type, target)` | `alias` | Create an ifunc. |

## Queries

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.function_count()` | `i64` | Number of functions. |
| `@pllvm.global_count()` | `i64` | Number of globals. |
| `@pllvm.module_function(index)` | `function` | Function by index. |
| `@pllvm.module_global(index)` | `global` | Global by index. |
| `@pllvm.function_name(function)` | `str` | Function name. |
| `@pllvm.global_name(global)` | `str` | Global name. |
| `@pllvm.lookup_function(symbol)` | `function` | Look up a function. |
| `@pllvm.lookup_global(symbol)` | `global` | Look up a global. |
| `@pllvm.function_param_count(function)` | `i64` | Parameter count. |
| `@pllvm.function_block_count(function)` | `i64` | Block count. |
| `@pllvm.block_instruction_count(block)` | `i64` | Instruction count. |
| `@pllvm.instruction_operand_count(value)` | `i64` | Operand count. |
| `@pllvm.value_use_count(value)` | `i64` | Number of uses. |
| `@pllvm.function_param(function, index)` | `value` | Parameter by index. |
| `@pllvm.function_block(function, index)` | `block` | Block by index. |
| `@pllvm.block_instruction(block, index)` | `value` | Instruction by index. |
| `@pllvm.instruction_operand(value, index)` | `value` | Operand by index. |
| `@pllvm.value_use(value, index)` | `value` | User instruction by index. |
| `@pllvm.instruction_opcode(value)` | `i64` | Opcode number. |
| `@pllvm.instruction_flags(value)` | `i64` | Instruction flag mask. |
| `@pllvm.instruction_result_type(value)` | `type` | Result type. |
| `@pllvm.function_attr_count(function)` | `i64` | Function attribute count. |
| `@pllvm.return_attr_count(function)` | `i64` | Return attribute count. |
| `@pllvm.param_attr_count(function, parameter)` | `i64` | Parameter attribute count. |
| `@pllvm.global_attr_count(global)` | `i64` | Global attribute count. |
| `@pllvm.function_attr(function, index)` | `attribute` | Function attribute. |
| `@pllvm.return_attr(function, index)` | `attribute` | Return attribute. |
| `@pllvm.param_attr(function, parameter, index)` | `attribute` | Parameter attribute. |
| `@pllvm.global_attr(global, index)` | `attribute` | Global attribute. |

## Insertion points and names

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.current_insertion_point()` | `ip` | Save the current point. |
| `@pllvm.insertion_point_at_end(block)` | `ip` | Point at the end of a block. |
| `@pllvm.insertion_point_before(value)` | `ip` | Point before an instruction. |
| `@pllvm.set_insertion_point(ip)` | `void` | Make a point current. |
| `@pllvm.split_block()` | `block` | Split at the current point and return the continuation. |
| `@pllvm.set_name(value, symbol)` | `void` | Attach an SSA name to a generated instruction. |

## Instructions

Instruction constructors use the current insertion point. Their operands
follow the corresponding LLVM instruction; see the
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) for operand
semantics. An optional trailing integer flag mask carries the instruction
facts (`nuw`, `nsw`, `exact`, and so on).

| Constructors | LLVM instruction | Operands |
| --- | --- | --- |
| `@pllvm.add`, `sub`, `mul`, `udiv`, `sdiv`, `urem`, `srem`, `shl`, `lshr`, `ashr`, `and`, `or`, `xor` | Same | `(lhs, rhs[, flags])` |
| `@pllvm.fadd`, `fsub`, `fmul`, `fdiv`, `frem` | Same | `(lhs, rhs[, flags])` |
| `@pllvm.fneg` | `fneg` | `(value[, flags])` |
| `@pllvm.icmp`, `fcmp` | Same | `(predicate, lhs, rhs[, flags])` |
| `@pllvm.select` | `select` | `(condition, true_value, false_value[, flags])` |
| `@pllvm.phi` | `phi` | `(type, value, block, ...)` |
| `@pllvm.br` | `br` | `(block)` |
| `@pllvm.cond_br` | `br` | `(condition, true_block, false_block)` |
| `@pllvm.switch` | `switch` | `(condition, default_block, value, block, ...)` |
| `@pllvm.indirectbr` | `indirectbr` | `(address, block, ...)` |
| `@pllvm.call`, `invoke`, `callbr` | Same | `(callee, return_type, arguments..., [flags], [calling_convention], [destination_blocks...])` |
| `@pllvm.ret` | `ret` | `([value])` |
| `@pllvm.resume` | `resume` | `(value)` |
| `@pllvm.unreachable` | `unreachable` | none |
| `@pllvm.alloca` | `alloca` | `(type[, count][, address_space][, flags][, alignment])` |
| `@pllvm.load` | `load` | `(type, pointer[, flags][, alignment][, ordering][, scope])` |
| `@pllvm.store` | `store` | `(value, pointer[, flags][, alignment][, ordering][, scope])` |
| `@pllvm.getelementptr`, `gep` | `getelementptr` | `(source_type, pointer, indices...[, flags])` |
| `@pllvm.extractvalue`, `insertvalue` | Same | `(aggregate[, value], indices...)` |
| `@pllvm.extractelement`, `insertelement` | Same | `(vector[, value], index)` |
| `@pllvm.shufflevector` | `shufflevector` | `(first, second, mask)` |
| `@pllvm.va_arg` | `va_arg` | `(pointer, type)` |
| `@pllvm.freeze` | `freeze` | `(value)` |
| `@pllvm.trunc`, `zext`, `sext`, `fptrunc`, `fpext`, `fptoui`, `fptosi`, `uitofp`, `sitofp`, `ptrtoint`, `ptrtoaddr`, `inttoptr`, `bitcast`, `addrspacecast` | Same | `(value, target_type)` |
| `@pllvm.instruction` | generic | `(opcode, operands, result_type[, indices[, flags[, predicate[, alignment[, extra]]]]])` |

## Attributes

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.attribute_enum(name)` | `attribute` | Enum attribute. |
| `@pllvm.attribute_string(name, value)` | `attribute` | String attribute. |
| `@pllvm.attribute_int(name[, value])` | `attribute` | Integer attribute; special-cases alignment, allocsize, memory, nofpclass, and uwtable. |
| `@pllvm.attribute_type(name[, type])` | `attribute` | Type attribute such as `byval` or `sret`. |
| `@pllvm.attribute_memory([mask])` | `attribute` | Memory attribute. |
| `@pllvm.attribute_captures([other[, ret]])` | `attribute` | Captures attribute. |
| `@pllvm.attribute_allocsize(size[, count])` | `attribute` | Allocsize attribute. |
| `@pllvm.attribute_vscale_range(min[, max])` | `attribute` | VScale range attribute. |
| `@pllvm.attribute_range(start, end)` | `attribute` | Range attribute. |
| `@pllvm.attribute_dead_on_return()` | `attribute` | Dead-on-return attribute. |
| `@pllvm.attribute_allockind(kind)` | `attribute` | Alloc-kind attribute. |
| `@pllvm.attribute_initializes(value)` | `attribute` | Initializes attribute. |
| `@pllvm.attribute_denormal(name, value)` | `attribute` | Denormal-mode attribute. |
| `@pllvm.add_function_attr(function, attribute)` | `void` | Attach a function attribute. |
| `@pllvm.add_return_attr(function, attribute)` | `void` | Attach a return attribute. |
| `@pllvm.add_param_attr(function, parameter, attribute)` | `void` | Attach a parameter attribute. |
| `@pllvm.add_global_attr(global, attribute)` | `void` | Attach a global attribute. |
| `@pllvm.add_call_site_attr(call, attribute)` | `void` | Attach a call-site attribute. |
| `@pllvm.add_operand_bundle(call, name, inputs)` | `void` | Add an operand bundle. |

## Metadata

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.metadata_string(value)` | `metadata` | String node. |
| `@pllvm.metadata_int(value)` | `metadata` | 32-bit integer node. |
| `@pllvm.metadata_int_width(width[, value])` | `metadata` | Integer node with a chosen width. |
| `@pllvm.metadata_float(value)` | `metadata` | Floating-point node. |
| `@pllvm.metadata_node(operands)` | `metadata` | Tuple node. |
| `@pllvm.metadata_distinct_node(operands)` | `metadata` | Distinct tuple node. |
| `@pllvm.metadata_null()` | `metadata` | Null node. |
| `@pllvm.metadata_global(symbol)` | `metadata` | Global reference node. |
| `@pllvm.named_metadata(name, operands)` | `metadata` | Named metadata node. |
| `@pllvm.attach_metadata(target, kind, node)` | `void` | Attach metadata to a function, global, alias, or instruction. |
| `@pllvm.attach_value_metadata(value, kind, node)` | `void` | Attach metadata to an instruction value. |
| `@pllvm.add_module_flag(node, name, behavior)` | `void` | Add a module flag. |
| `@pllvm.metadata_kind(node)` | `i64` | Metadata kind number. |
| `@pllvm.metadata_operand_count(node)` | `i64` | Operand count. |
| `@pllvm.metadata_operand(node, index)` | `metadata` | Operand by index. |
| `@pllvm.metadata_string_value(node)` | `str` | String value. |
| `@pllvm.metadata_int_value(node)` | `i64` | Integer value. |

## Debug information

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.di_file(name, directory)` | `metadata` | File. |
| `@pllvm.di_compile_unit(file, producer[, ...])` | `metadata` | Compile unit. |
| `@pllvm.di_basic_type(name, size, encoding)` | `metadata` | Basic type. |
| `@pllvm.di_subroutine_type(types)` | `metadata` | Subroutine type. |
| `@pllvm.di_composite_type(...)` | `metadata` | Composite type. |
| `@pllvm.di_member_type(...)` | `metadata` | Member type. |
| `@pllvm.di_derived_type(...)` | `metadata` | Derived type. |
| `@pllvm.di_subprogram(...)` | `metadata` | Subprogram. |
| `@pllvm.di_location(line, column[, scope])` | `metadata` | Source location. |
| `@pllvm.di_lexical_block(scope, ...)` | `metadata` | Lexical block. |
| `@pllvm.di_local_variable(...)` | `metadata` | Local variable. |
| `@pllvm.attach_debug_location(instruction, location)` | `void` | Attach a debug location. |
| `@pllvm.attach_subprogram(function, subprogram)` | `void` | Attach a subprogram. |
| `@pllvm.finalize_debug_info()` | `void` | Finalize debug metadata. |

## Property setters

All setters take the entity handle first. Enum-valued setters validate their
range and report a builder error on failure.

| Interfaces | Value |
| --- | --- |
| `@pllvm.set_function_linkage`, `set_function_visibility`, `set_function_calling_conv`, `set_function_dso_local`, `set_function_unnamed_addr` | integer |
| `@pllvm.set_function_alignment`, `set_function_preferred_alignment` | alignment in bytes |
| `@pllvm.set_function_section`, `set_function_comdat`, `set_function_partition`, `set_function_dll_storage`, `set_function_gc`, `set_function_personality`, `set_function_target_cpu`, `set_function_target_features`, `set_function_tune_cpu` | string or symbol |
| `@pllvm.set_function_prefix_data`, `set_function_prologue_data` | constant value |
| `@pllvm.set_global_linkage`, `set_global_visibility`, `set_global_dso_local`, `set_global_unnamed_addr`, `set_global_alignment`, `set_global_thread_local` | integer |
| `@pllvm.set_global_section`, `set_global_comdat`, `set_global_partition`, `set_global_dll_storage` | string or symbol |
| `@pllvm.set_global_initializer`, `set_global_externally_initialized` | value or integer |
| `@pllvm.set_alias_linkage`, `set_alias_visibility`, `set_alias_dso_local`, `set_alias_unnamed_addr`, `set_alias_partition`, `set_alias_thread_local` | integer or string |

## Errors and verification

| Interface | Result | Notes |
| --- | --- | --- |
| `@pllvm.error(message)` | `void` | Report a compile-time error. |
| `@pllvm.meta.error(message)` | `void` | Meta-level error. |
| `@pllvm.meta.warning(message)` | `void` | Meta-level warning. |
| `@pllvm.is_valid(handle)` | `i64` | `1` when the handle is valid. |
| `@pllvm.last_error()` | `str` | Last builder error. |
| `@pllvm.clear_error()` | `i64` | Clear the stored error. |
| `@pllvm.verify_module()` | `i64` | `1` when the module verifies. |
| `@pllvm.erase_function(function)` | `void` | Erase a function. |
| `@pllvm.erase_instruction(value)` | `void` | Erase an instruction. |
| `@pllvm.erase_block(block)` | `void` | Erase a block. |
| `@pllvm.erase_global(global)` | `void` | Erase a global. |
| `@pllvm.erase_metadata(metadata)` | `void` | Erase metadata. |
| `@pllvm.erase_named_metadata(metadata)` | `void` | Erase named metadata. |
| `@pllvm.replace_all_uses(value, replacement)` | `void` | Replace all uses of a value. |

## Reflection

These are spelled `@pllvm.meta.*` and are available in pure meta functions.

| Interface | Result | Notes |
| --- | --- | --- |
| `type_size(type)`, `type_align(type)` | `i64` | Size and ABI alignment. |
| `type_is_void(type)`, `type_is_integer(type)`, `type_is_float(type)`, `type_is_pointer(type)`, `type_is_array(type)`, `type_is_vector(type)`, `type_is_struct(type)`, `type_is_function(type)` | `i1` | Type predicates. |
| `size_is(type, value)`, `size_le(type, value)`, `size_ge(type, value)` | `i1` | Size comparison. |
| `align_is(type, value)`, `align_le(type, value)`, `align_ge(type, value)` | `i1` | Alignment comparison. |
| `field_index_is(type, name, index)`, `field_offset_is(type, name, offset)` | `i1` | Field checks. |
| `struct_field_count(type)`, `array_length(type)`, `function_param_count(type)` | `i64` | Aggregate counts. |
| `field_index(type, name)`, `field_offset(type, name)` | `i64` | Field lookup. |
| `struct_field_type(type, index)` | `type` | Field type. |
| `function_return_type(type)`, `function_param_type(type, index)` | `type` | Function type components. |
| `type_kind(type)` | `i64` | Type-kind number. |
| `require_true(condition)`, `require_false(condition)` | `void` | Assert a condition. |
| `require_field_count(type, count)`, `require_array_length(type, count)`, `require_param_count(type, count)` | `void` | Assert aggregate shape. |
| `require_type_size(type, size)`, `require_type_align(type, align)` | `void` | Assert layout. |

Reflection names return compile-time values and do not emit IR.

## Low-level ABI symbols

The JIT also binds builder and meta-value symbols for generated meta code. They
are implementation details of the ABI rather than the source-level surface
above; use them only when writing code against the C ABI.

Additional builder symbols:

- `@pllvm.atomicrmw`, `@pllvm.cmpxchg`, `@pllvm.fence`, `@pllvm.cast`
- `@pllvm.instruction_metadata`
- `@pllvm.catch_pad`, `@pllvm.catch_ret`, `@pllvm.catch_switch`,
  `@pllvm.cleanup_pad`, `@pllvm.cleanup_ret`, `@pllvm.landing_pad`
- `@pllvm.extract_element`, `@pllvm.extract_value`, `@pllvm.insert_element`,
  `@pllvm.insert_value`, `@pllvm.shuffle_vector`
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

## See also

- [Procedural macros](proc-macros.md) for the workflow and examples.
- [Types and constants](types.md) for type syntax and layout assertions.
- [LLVM Language Reference](https://llvm.org/docs/LangRef.html) for instruction
  and metadata semantics.
