// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_IR_BUILDERABI_H
#define PLLVM_IR_BUILDERABI_H

#include <cstddef>
#include <cstdint>

/// C ABI used by JIT-compiled meta code. Handles are opaque 64-bit values.
extern "C" {

void *pllvm_builder_create(const char *name, size_t nameLength,
                           const char *triple, size_t tripleLength);
void pllvm_builder_destroy(void *builder);
void pllvm_builder_set_current(void *builder);

uint64_t pllvm_builder_module(void *builder);
uint64_t pllvm_builder_integer_type(void *builder, unsigned bits);
uint64_t pllvm_builder_float_type(void *builder, unsigned kind);
uint64_t pllvm_builder_pointer_type(void *builder, unsigned addressSpace);
uint64_t pllvm_builder_array_type(void *builder, uint64_t element,
                                  uint64_t count);
uint64_t pllvm_builder_vector_type(void *builder, uint64_t element,
                                   uint64_t count, int scalable);
uint64_t pllvm_builder_struct_type(void *builder, const uint64_t *fields,
                                   size_t count, int packed);
uint64_t pllvm_builder_struct_type_named(void *builder, const uint64_t *fields,
                                         size_t count, int packed,
                                         const char *name, size_t nameLength);
uint64_t pllvm_builder_function_type(void *builder, uint64_t result,
                                     const uint64_t *params, size_t count,
                                     int varArg);
uint64_t pllvm_builder_function(void *builder, uint64_t type, const char *name,
                                size_t nameLength, unsigned linkage);
uint64_t pllvm_builder_global(void *builder, uint64_t type, const char *name,
                              size_t nameLength, int isConstant);
uint64_t pllvm_builder_alias(void *builder, uint64_t type, const char *name,
                             size_t nameLength, uint64_t aliasee,
                             unsigned linkage);
uint64_t pllvm_builder_ifunc(void *builder, uint64_t type, const char *name,
                             size_t nameLength, uint64_t resolver,
                             unsigned linkage);
int pllvm_builder_set_function_linkage(void *builder, uint64_t function,
                                       unsigned linkage);
int pllvm_builder_set_function_visibility(void *builder, uint64_t function,
                                          unsigned visibility);
int pllvm_builder_set_function_calling_conv(void *builder, uint64_t function,
                                            unsigned convention);
int pllvm_builder_set_function_dso_local(void *builder, uint64_t function,
                                         int dsoLocal);
int pllvm_builder_set_function_unnamed_addr(void *builder, uint64_t function,
                                            unsigned kind);
int pllvm_builder_set_function_section(void *builder, uint64_t function,
                                       const char *section,
                                       size_t sectionLength);
int pllvm_builder_set_function_comdat(void *builder, uint64_t function,
                                      const char *name, size_t nameLength);
int pllvm_builder_set_global_linkage(void *builder, uint64_t global,
                                     unsigned linkage);
int pllvm_builder_set_global_visibility(void *builder, uint64_t global,
                                        unsigned visibility);
int pllvm_builder_set_global_thread_local(void *builder, uint64_t global,
                                          int threadLocal, unsigned model);
int pllvm_builder_set_global_dso_local(void *builder, uint64_t global,
                                       int dsoLocal);
int pllvm_builder_set_global_unnamed_addr(void *builder, uint64_t global,
                                          unsigned kind);
int pllvm_builder_set_global_section(void *builder, uint64_t global,
                                     const char *section, size_t sectionLength);
int pllvm_builder_set_global_comdat(void *builder, uint64_t global,
                                    const char *name, size_t nameLength);
int pllvm_builder_set_global_alignment(void *builder, uint64_t global,
                                       uint64_t alignment);
int pllvm_builder_set_global_externally_initialized(void *builder,
                                                    uint64_t global, int value);
int pllvm_builder_set_global_initializer(void *builder, uint64_t global,
                                         uint64_t value);
int pllvm_builder_add_return_attr(void *builder, uint64_t function,
                                  uint64_t attribute);
int pllvm_builder_add_param_attr(void *builder, uint64_t function,
                                 unsigned index, uint64_t attribute);
int pllvm_builder_add_global_attr(void *builder, uint64_t global,
                                  uint64_t attribute);
uint64_t pllvm_builder_constant_float(void *builder, uint64_t type,
                                      double value);
uint64_t pllvm_builder_constant_float_bits(void *builder, uint64_t type,
                                           uint64_t bits, unsigned width);
uint64_t pllvm_builder_constant_string(void *builder, uint64_t type,
                                       const char *value, size_t valueLength);
uint64_t pllvm_builder_constant_array(void *builder, uint64_t type,
                                      const uint64_t *elements, size_t count);
uint64_t pllvm_builder_constant_struct(void *builder, uint64_t type,
                                       const uint64_t *elements, size_t count);
uint64_t pllvm_builder_constant_vector(void *builder, uint64_t type,
                                       const uint64_t *elements, size_t count);
uint64_t pllvm_builder_constant_inline_asm(void *builder, uint64_t functionType,
                                           const char *asmString,
                                           size_t asmLength,
                                           const char *constraints,
                                           size_t constraintsLength,
                                           int sideEffects);
uint64_t pllvm_builder_constant_block_address(void *builder, uint64_t function,
                                              uint64_t block);
uint64_t pllvm_builder_constant_expr(void *builder, unsigned opcode,
                                     uint64_t type, const uint64_t *operands,
                                     size_t count, unsigned predicate);
uint64_t pllvm_builder_metadata_distinct_node(void *builder,
                                              const uint64_t *operands,
                                              size_t count);
uint64_t pllvm_builder_metadata_float(void *builder, double value);
uint64_t pllvm_builder_metadata_null(void *builder);
uint64_t pllvm_builder_metadata_global(void *builder, uint64_t value);
int pllvm_builder_attach_value_metadata(void *builder, uint64_t value,
                                        const char *kind, size_t kindLength,
                                        uint64_t metadata);

uint64_t pllvm_builder_block(void *builder, uint64_t function, const char *name,
                             size_t nameLength);
uint64_t pllvm_builder_param(void *builder, uint64_t block, uint64_t type,
                             const char *name, size_t nameLength);
uint64_t pllvm_builder_global_in_address_space(void *builder, uint64_t type,
                                               const char *name,
                                               size_t nameLength,
                                               int isConstant,
                                               unsigned addressSpace);
uint64_t pllvm_builder_constant_int(void *builder, uint64_t type,
                                    uint64_t value);
uint64_t pllvm_builder_instruction(void *builder, unsigned opcode,
                                   uint64_t block, const uint64_t *operands,
                                   size_t count, uint64_t type);
uint64_t pllvm_builder_attribute_string(void *builder, const char *name,
                                        size_t nameLength, const char *value,
                                        size_t valueLength);
uint64_t pllvm_builder_attribute_int(void *builder, const char *name,
                                     size_t nameLength, uint64_t value);
uint64_t pllvm_builder_attribute_type(void *builder, const char *name,
                                      size_t nameLength, uint64_t type);
uint64_t pllvm_builder_metadata_node(void *builder, const uint64_t *operands,
                                     size_t count);
uint64_t pllvm_builder_attach_metadata(void *builder, uint64_t instruction,
                                       const char *kind, size_t kindLength,
                                       uint64_t metadata);
uint64_t pllvm_builder_named_metadata(void *builder, const char *name,
                                      size_t nameLength,
                                      const uint64_t *operands, size_t count);
uint64_t pllvm_builder_attribute_enum(void *builder, const char *name,
                                      size_t nameLength);
int pllvm_builder_add_function_attr(void *builder, uint64_t function,
                                    uint64_t attribute);
uint64_t pllvm_builder_metadata_string(void *builder, const char *text,
                                       size_t textLength);
uint64_t pllvm_builder_metadata_int(void *builder, uint32_t value);
uint64_t pllvm_builder_di_file(void *builder, const char *filename,
                               size_t filenameLength, const char *directory,
                               size_t directoryLength);
uint64_t pllvm_builder_di_compile_unit(
    void *builder, uint64_t file, const char *producer, size_t producerLength,
    unsigned language, int isOptimized, const char *flags, size_t flagsLength,
    unsigned runtimeVersion, unsigned emissionKind);
uint64_t pllvm_builder_di_basic_type(void *builder, const char *name,
                                     size_t nameLength, uint64_t sizeInBits,
                                     unsigned encoding, unsigned flags);
uint64_t pllvm_builder_di_subroutine_type(void *builder, const uint64_t *types,
                                          size_t count, unsigned flags);
uint64_t pllvm_builder_di_composite_type(void *builder, unsigned kind,
                                         uint64_t scope, const char *name,
                                         size_t nameLength, uint64_t file,
                                         unsigned line, uint64_t sizeInBits,
                                         unsigned alignInBits, unsigned flags,
                                         const uint64_t *elements,
                                         size_t count);
uint64_t pllvm_builder_di_member_type(void *builder, uint64_t scope,
                                      const char *name, size_t nameLength,
                                      uint64_t file, unsigned line,
                                      uint64_t sizeInBits, unsigned alignInBits,
                                      uint64_t offsetInBits, unsigned flags,
                                      uint64_t type);
uint64_t pllvm_builder_di_derived_type(void *builder, unsigned kind,
                                       uint64_t base, const char *name,
                                       size_t nameLength, uint64_t file,
                                       unsigned line, uint64_t sizeInBits,
                                       unsigned alignInBits, unsigned flags,
                                       uint64_t scope);
uint64_t pllvm_builder_di_subprogram(
    void *builder, uint64_t scope, const char *name, size_t nameLength,
    const char *linkageName, size_t linkageLength, uint64_t file, unsigned line,
    uint64_t type, unsigned scopeLine, unsigned flags, unsigned spFlags);
uint64_t pllvm_builder_di_location(void *builder, unsigned line,
                                   unsigned column, uint64_t scope,
                                   uint64_t inlinedAt);
uint64_t pllvm_builder_di_lexical_block(void *builder, uint64_t scope,
                                        uint64_t file, unsigned line,
                                        unsigned column);
uint64_t pllvm_builder_di_local_variable(void *builder, uint64_t scope,
                                         const char *name, size_t nameLength,
                                         uint64_t file, unsigned line,
                                         uint64_t type, unsigned argNumber,
                                         unsigned flags);
int pllvm_builder_attach_debug_location(void *builder, uint64_t instruction,
                                        uint64_t location);
int pllvm_builder_attach_subprogram(void *builder, uint64_t function,
                                    uint64_t subprogram);
int pllvm_builder_finalize_debug_info(void *builder);
uint64_t pllvm_builder_metadata_kind(void *builder, uint64_t metadata,
                                     char *buffer, size_t capacity);
uint64_t pllvm_builder_metadata_operand_count(void *builder, uint64_t metadata);
uint64_t pllvm_builder_metadata_operand(void *builder, uint64_t metadata,
                                        unsigned index);
uint64_t pllvm_builder_metadata_string_value(void *builder, uint64_t metadata,
                                             char *buffer, size_t capacity);
uint64_t pllvm_builder_metadata_int_value(void *builder, uint64_t metadata);
uint64_t pllvm_builder_instruction_metadata(void *builder, uint64_t instruction,
                                            const char *kind,
                                            size_t kindLength);
int pllvm_builder_add_module_flag(void *builder, uint64_t metadata,
                                  const char *name, size_t nameLength,
                                  unsigned behavior);
uint64_t pllvm_builder_function_name(void *builder, uint64_t function,
                                     char *buffer, size_t capacity);
int pllvm_builder_erase_function(void *builder, uint64_t function);
int pllvm_builder_erase_instruction(void *builder, uint64_t instruction);
int pllvm_builder_erase_block(void *builder, uint64_t block);
int pllvm_builder_erase_global(void *builder, uint64_t global);
int pllvm_builder_erase_metadata(void *builder, uint64_t metadata);
int pllvm_builder_erase_named_metadata(void *builder, uint64_t metadata);
int pllvm_builder_replace_all_uses(void *builder, uint64_t value,
                                   uint64_t replacement);
uint64_t pllvm_builder_module_triple(void *builder, char *buffer,
                                     size_t capacity);
uint64_t pllvm_builder_module_data_layout(void *builder, char *buffer,
                                          size_t capacity);
void pllvm_builder_set_module_data_layout(void *builder, const char *layout,
                                          size_t length);
int pllvm_builder_add_call_function_attr(void *builder, uint64_t call,
                                         uint64_t attribute);
int pllvm_builder_add_call_return_attr(void *builder, uint64_t call,
                                       uint64_t attribute);
int pllvm_builder_add_call_param_attr(void *builder, uint64_t call,
                                      unsigned index, uint64_t attribute);
uint64_t pllvm_builder_add_operand_bundle(void *builder, uint64_t call,
                                          const char *tag, size_t tagLength,
                                          const uint64_t *inputs, size_t count);
int pllvm_builder_is_valid(void *builder, uint64_t handle);
uint64_t pllvm_builder_print(void *builder, char *buffer, size_t capacity);
uint64_t pllvm_builder_last_error(void *builder, char *buffer, size_t capacity);
void pllvm_builder_clear_error(void *builder);

uint64_t pllvm_builder_type_kind(void *builder, uint64_t type);
uint64_t pllvm_builder_type_size(void *builder, uint64_t type);
uint64_t pllvm_builder_type_align(void *builder, uint64_t type);
uint64_t pllvm_builder_struct_field_count(void *builder, uint64_t type);
uint64_t pllvm_builder_struct_field(void *builder, uint64_t type,
                                    unsigned index);
uint64_t pllvm_builder_array_length(void *builder, uint64_t type);
uint64_t pllvm_builder_array_element(void *builder, uint64_t type);
uint64_t pllvm_builder_function_return(void *builder, uint64_t type);
uint64_t pllvm_builder_function_param_count(void *builder, uint64_t type);
uint64_t pllvm_builder_function_param(void *builder, uint64_t type,
                                      unsigned index);
int pllvm_builder_function_vararg(void *builder, uint64_t type);
uint64_t pllvm_builder_type_name(void *builder, uint64_t type, char *buffer,
                                 size_t capacity);
uint64_t pllvm_builder_br(void *builder, uint64_t block, uint64_t target);
uint64_t pllvm_builder_cond_br(void *builder, uint64_t block,
                               uint64_t condition, uint64_t trueBlock,
                               uint64_t falseBlock);
uint64_t pllvm_builder_icmp(void *builder, unsigned predicate, uint64_t block,
                            uint64_t lhs, uint64_t rhs);
uint64_t pllvm_builder_fcmp(void *builder, unsigned predicate, uint64_t block,
                            uint64_t lhs, uint64_t rhs);
uint64_t pllvm_builder_fneg(void *builder, uint64_t block, uint64_t value,
                            const char *name, size_t nameLength);
uint64_t pllvm_builder_call(void *builder, uint64_t block, uint64_t callee,
                            const uint64_t *arguments, size_t count,
                            const char *name, size_t nameLength);
uint64_t pllvm_builder_alloca(void *builder, uint64_t block, uint64_t type,
                              uint64_t count, uint32_t alignment);
uint64_t pllvm_builder_load(void *builder, uint64_t block, uint64_t type,
                            uint64_t pointer, uint32_t alignment,
                            int isVolatile);
uint64_t pllvm_builder_store(void *builder, uint64_t block, uint64_t value,
                             uint64_t pointer, uint32_t alignment,
                             int isVolatile);
uint64_t pllvm_builder_gep(void *builder, uint64_t block, uint64_t sourceType,
                           uint64_t pointer, const uint64_t *indices,
                           size_t count, int inbounds);
uint64_t pllvm_builder_cast(void *builder, unsigned opcode, uint64_t block,
                            uint64_t value, uint64_t targetType);
uint64_t pllvm_builder_select(void *builder, uint64_t block, uint64_t condition,
                              uint64_t trueValue, uint64_t falseValue);
uint64_t pllvm_builder_phi(void *builder, uint64_t block, uint64_t type,
                           const uint64_t *values, const uint64_t *blocks,
                           size_t count);
uint64_t pllvm_builder_switch(void *builder, uint64_t block, uint64_t condition,
                              uint64_t defaultBlock, const uint64_t *caseValues,
                              const uint64_t *caseBlocks, size_t count);
uint64_t pllvm_builder_indirect_br(void *builder, uint64_t block,
                                   uint64_t address,
                                   const uint64_t *destinations, size_t count);
uint64_t pllvm_builder_invoke(void *builder, uint64_t block, uint64_t callee,
                              const uint64_t *arguments, size_t count,
                              uint64_t normalBlock, uint64_t unwindBlock,
                              const char *name, size_t nameLength);
uint64_t pllvm_builder_callbr(void *builder, uint64_t block, uint64_t callee,
                              const uint64_t *arguments, size_t count,
                              uint64_t fallthroughBlock,
                              const uint64_t *indirectBlocks,
                              size_t indirectCount, const char *name,
                              size_t nameLength);
uint64_t pllvm_builder_resume(void *builder, uint64_t block, uint64_t value);
uint64_t pllvm_builder_unreachable(void *builder, uint64_t block);
uint64_t pllvm_builder_fence(void *builder, uint64_t block, unsigned ordering,
                             const char *syncScope, size_t scopeLength);
uint64_t pllvm_builder_cmpxchg(void *builder, uint64_t block, uint64_t pointer,
                               uint64_t compare, uint64_t newValue,
                               unsigned successOrdering,
                               unsigned failureOrdering, int weak);
uint64_t pllvm_builder_atomicrmw(void *builder, uint64_t block,
                                 unsigned operation, uint64_t pointer,
                                 uint64_t value, unsigned ordering,
                                 int isVolatile);
uint64_t pllvm_builder_extract_element(void *builder, uint64_t block,
                                       uint64_t vector, uint64_t index);
uint64_t pllvm_builder_insert_element(void *builder, uint64_t block,
                                      uint64_t vector, uint64_t value,
                                      uint64_t index);
uint64_t pllvm_builder_shuffle_vector(void *builder, uint64_t block,
                                      uint64_t first, uint64_t second,
                                      uint64_t mask);
uint64_t pllvm_builder_extract_value(void *builder, uint64_t block,
                                     uint64_t aggregate, unsigned index);
uint64_t pllvm_builder_insert_value(void *builder, uint64_t block,
                                    uint64_t aggregate, uint64_t value,
                                    unsigned index);
uint64_t pllvm_builder_va_arg(void *builder, uint64_t block, uint64_t list,
                              uint64_t type);
uint64_t pllvm_builder_landing_pad(void *builder, uint64_t block, uint64_t type,
                                   uint64_t personality, uint64_t clause);
uint64_t pllvm_builder_catch_pad(void *builder, uint64_t block, uint64_t type,
                                 const uint64_t *arguments, size_t count);
uint64_t pllvm_builder_cleanup_pad(void *builder, uint64_t block, uint64_t type,
                                   const uint64_t *arguments, size_t count);
uint64_t pllvm_builder_catch_switch(void *builder, uint64_t block,
                                    uint64_t parentPad, uint64_t defaultPad,
                                    const uint64_t *handlers, size_t count);
uint64_t pllvm_builder_catch_ret(void *builder, uint64_t block,
                                 uint64_t catchPad, uint64_t target);
uint64_t pllvm_builder_cleanup_ret(void *builder, uint64_t block,
                                   uint64_t cleanupPad, uint64_t unwindTarget);
uint64_t pllvm_builder_freeze(void *builder, uint64_t block, uint64_t value,
                              const char *name, size_t nameLength);
uint64_t pllvm_builder_constant_zero(void *builder, uint64_t type);
uint64_t pllvm_builder_constant_null(void *builder, uint64_t type);
uint64_t pllvm_builder_undef(void *builder, uint64_t type);
uint64_t pllvm_builder_poison(void *builder, uint64_t type);
uint64_t pllvm_builder_ret(void *builder, uint64_t block, uint64_t value);
int pllvm_builder_verify(void *builder);

uint64_t pllvm_current_module(void);
uint64_t pllvm_integer_type(unsigned bits);
uint64_t pllvm_function_type(uint64_t result, const uint64_t *params,
                             size_t count, int varArg);
uint64_t pllvm_function(uint64_t type, const char *name, size_t nameLength);
uint64_t pllvm_global(uint64_t type, const char *name, size_t nameLength,
                      int isConstant);
uint64_t pllvm_block(uint64_t function, const char *name, size_t nameLength);
uint64_t pllvm_param(uint64_t block, uint64_t type, const char *name,
                     size_t nameLength);
uint64_t pllvm_add(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength);
uint64_t pllvm_sub(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength);
uint64_t pllvm_mul(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength);
uint64_t pllvm_attribute(const char *name, size_t nameLength);
uint64_t pllvm_attribute_string(const char *name, size_t nameLength,
                                const char *value, size_t valueLength);
uint64_t pllvm_attribute_int(const char *name, size_t nameLength,
                             uint64_t value);
uint64_t pllvm_attribute_type(const char *name, size_t nameLength,
                              uint64_t type);
uint64_t pllvm_instruction(unsigned opcode, uint64_t block,
                           const uint64_t *operands, size_t count,
                           uint64_t type);
uint64_t pllvm_metadata_node(const uint64_t *operands, size_t count);
uint64_t pllvm_attach_metadata(uint64_t instruction, const char *kind,
                               size_t kindLength, uint64_t metadata);
uint64_t pllvm_named_metadata(const char *name, size_t nameLength,
                              const uint64_t *operands, size_t count);
uint64_t pllvm_metadata_string(const char *text, size_t textLength);
uint64_t pllvm_metadata_int(uint32_t value);
uint64_t pllvm_di_file(const char *filename, size_t filenameLength,
                       const char *directory, size_t directoryLength);
uint64_t pllvm_di_compile_unit(uint64_t file, const char *producer,
                               size_t producerLength, unsigned language,
                               int isOptimized, const char *flags,
                               size_t flagsLength, unsigned runtimeVersion,
                               unsigned emissionKind);
uint64_t pllvm_di_basic_type(const char *name, size_t nameLength,
                             uint64_t sizeInBits, unsigned encoding,
                             unsigned flags);
uint64_t pllvm_di_subroutine_type(const uint64_t *types, size_t count,
                                  unsigned flags);
uint64_t pllvm_di_composite_type(unsigned kind, uint64_t scope,
                                 const char *name, size_t nameLength,
                                 uint64_t file, unsigned line,
                                 uint64_t sizeInBits, unsigned alignInBits,
                                 unsigned flags, const uint64_t *elements,
                                 size_t count);
uint64_t pllvm_di_member_type(uint64_t scope, const char *name,
                              size_t nameLength, uint64_t file, unsigned line,
                              uint64_t sizeInBits, unsigned alignInBits,
                              uint64_t offsetInBits, unsigned flags,
                              uint64_t type);
uint64_t pllvm_di_derived_type(unsigned kind, uint64_t base, const char *name,
                               size_t nameLength, uint64_t file, unsigned line,
                               uint64_t sizeInBits, unsigned alignInBits,
                               unsigned flags, uint64_t scope);
uint64_t pllvm_di_subprogram(uint64_t scope, const char *name,
                             size_t nameLength, const char *linkageName,
                             size_t linkageLength, uint64_t file, unsigned line,
                             uint64_t type, unsigned scopeLine, unsigned flags,
                             unsigned spFlags);
uint64_t pllvm_di_location(unsigned line, unsigned column, uint64_t scope,
                           uint64_t inlinedAt);
uint64_t pllvm_di_lexical_block(uint64_t scope, uint64_t file, unsigned line,
                                unsigned column);
uint64_t pllvm_di_local_variable(uint64_t scope, const char *name,
                                 size_t nameLength, uint64_t file,
                                 unsigned line, uint64_t type,
                                 unsigned argNumber, unsigned flags);
int pllvm_attach_debug_location(uint64_t instruction, uint64_t location);
int pllvm_attach_subprogram(uint64_t function, uint64_t subprogram);
int pllvm_finalize_debug_info();
uint64_t pllvm_metadata_kind(uint64_t metadata, char *buffer, size_t capacity);
uint64_t pllvm_metadata_operand_count(uint64_t metadata);
uint64_t pllvm_metadata_operand(uint64_t metadata, unsigned index);
uint64_t pllvm_metadata_string_value(uint64_t metadata, char *buffer,
                                     size_t capacity);
uint64_t pllvm_metadata_int_value(uint64_t metadata);
uint64_t pllvm_instruction_metadata(uint64_t instruction, const char *kind,
                                    size_t kindLength);
uint64_t pllvm_ret(uint64_t block, uint64_t value);

uint64_t pllvm_type_kind(uint64_t type);
uint64_t pllvm_type_size(uint64_t type);
uint64_t pllvm_type_align(uint64_t type);
uint64_t pllvm_struct_field_count(uint64_t type);
uint64_t pllvm_struct_field(uint64_t type, unsigned index);
uint64_t pllvm_array_length(uint64_t type);
uint64_t pllvm_array_element(uint64_t type);
uint64_t pllvm_function_return(uint64_t type);
uint64_t pllvm_function_param_count(uint64_t type);
uint64_t pllvm_function_param(uint64_t type, unsigned index);
int pllvm_function_vararg(uint64_t type);
uint64_t pllvm_type_name(uint64_t type, char *buffer, size_t capacity);
uint64_t pllvm_br(uint64_t block, uint64_t target);
uint64_t pllvm_cond_br(uint64_t block, uint64_t condition, uint64_t trueBlock,
                       uint64_t falseBlock);
uint64_t pllvm_icmp(unsigned predicate, uint64_t block, uint64_t lhs,
                    uint64_t rhs);
uint64_t pllvm_fcmp(unsigned predicate, uint64_t block, uint64_t lhs,
                    uint64_t rhs);
uint64_t pllvm_fneg(uint64_t block, uint64_t value, const char *name,
                    size_t nameLength);
uint64_t pllvm_call(uint64_t block, uint64_t callee, const uint64_t *arguments,
                    size_t count, const char *name, size_t nameLength);
uint64_t pllvm_alloca(uint64_t block, uint64_t type, uint64_t count,
                      uint32_t alignment);
uint64_t pllvm_load(uint64_t block, uint64_t type, uint64_t pointer,
                    uint32_t alignment, int isVolatile);
uint64_t pllvm_store(uint64_t block, uint64_t value, uint64_t pointer,
                     uint32_t alignment, int isVolatile);
uint64_t pllvm_gep(uint64_t block, uint64_t sourceType, uint64_t pointer,
                   const uint64_t *indices, size_t count, int inbounds);
uint64_t pllvm_cast(unsigned opcode, uint64_t block, uint64_t value,
                    uint64_t targetType);
uint64_t pllvm_select(uint64_t block, uint64_t condition, uint64_t trueValue,
                      uint64_t falseValue);
uint64_t pllvm_phi(uint64_t block, uint64_t type, const uint64_t *values,
                   const uint64_t *blocks, size_t count);
uint64_t pllvm_switch(uint64_t block, uint64_t condition, uint64_t defaultBlock,
                      const uint64_t *caseValues, const uint64_t *caseBlocks,
                      size_t count);
uint64_t pllvm_indirect_br(uint64_t block, uint64_t address,
                           const uint64_t *destinations, size_t count);
uint64_t pllvm_invoke(uint64_t block, uint64_t callee,
                      const uint64_t *arguments, size_t count,
                      uint64_t normalBlock, uint64_t unwindBlock,
                      const char *name, size_t nameLength);
uint64_t pllvm_callbr(uint64_t block, uint64_t callee,
                      const uint64_t *arguments, size_t count,
                      uint64_t fallthroughBlock, const uint64_t *indirectBlocks,
                      size_t indirectCount, const char *name,
                      size_t nameLength);
uint64_t pllvm_resume(uint64_t block, uint64_t value);
uint64_t pllvm_unreachable(uint64_t block);
uint64_t pllvm_fence(uint64_t block, unsigned ordering, const char *syncScope,
                     size_t scopeLength);
uint64_t pllvm_cmpxchg(uint64_t block, uint64_t pointer, uint64_t compare,
                       uint64_t newValue, unsigned successOrdering,
                       unsigned failureOrdering, int weak);
uint64_t pllvm_atomicrmw(uint64_t block, unsigned operation, uint64_t pointer,
                         uint64_t value, unsigned ordering, int isVolatile);
uint64_t pllvm_extract_element(uint64_t block, uint64_t vector, uint64_t index);
uint64_t pllvm_insert_element(uint64_t block, uint64_t vector, uint64_t value,
                              uint64_t index);
uint64_t pllvm_shuffle_vector(uint64_t block, uint64_t first, uint64_t second,
                              uint64_t mask);
uint64_t pllvm_extract_value(uint64_t block, uint64_t aggregate,
                             unsigned index);
uint64_t pllvm_insert_value(uint64_t block, uint64_t aggregate, uint64_t value,
                            unsigned index);
uint64_t pllvm_va_arg(uint64_t block, uint64_t list, uint64_t type);
uint64_t pllvm_landing_pad(uint64_t block, uint64_t type, uint64_t personality,
                           uint64_t clause);
uint64_t pllvm_catch_pad(uint64_t block, uint64_t type,
                         const uint64_t *arguments, size_t count);
uint64_t pllvm_cleanup_pad(uint64_t block, uint64_t type,
                           const uint64_t *arguments, size_t count);
uint64_t pllvm_catch_switch(uint64_t block, uint64_t parentPad,
                            uint64_t defaultPad, const uint64_t *handlers,
                            size_t count);
uint64_t pllvm_catch_ret(uint64_t block, uint64_t catchPad, uint64_t target);
uint64_t pllvm_cleanup_ret(uint64_t block, uint64_t cleanupPad,
                           uint64_t unwindTarget);
uint64_t pllvm_freeze(uint64_t block, uint64_t value, const char *name,
                      size_t nameLength);
uint64_t pllvm_constant_zero(uint64_t type);
uint64_t pllvm_constant_null(uint64_t type);
uint64_t pllvm_undef(uint64_t type);
uint64_t pllvm_poison(uint64_t type);
uint64_t pllvm_error(const char *message, size_t length);
void pllvm_reset_pending_error(void);
uint64_t pllvm_pending_error(char *buffer, size_t capacity);
uint64_t pllvm_verify_module(void);

} // extern "C"

#endif // PLLVM_IR_BUILDERABI_H
