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
uint64_t pllvm_builder_function_type(void *builder, uint64_t result,
                                     const uint64_t *params, size_t count,
                                     int varArg);
uint64_t pllvm_builder_function(void *builder, uint64_t type, const char *name,
                                size_t nameLength, unsigned linkage);
uint64_t pllvm_builder_global(void *builder, uint64_t type, const char *name,
                              size_t nameLength, int isConstant);
uint64_t pllvm_builder_block(void *builder, uint64_t function, const char *name,
                             size_t nameLength);
uint64_t pllvm_builder_param(void *builder, uint64_t block, uint64_t type,
                             const char *name, size_t nameLength);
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
int pllvm_builder_add_module_flag(void *builder, uint64_t metadata,
                                  const char *name, size_t nameLength,
                                  unsigned behavior);
uint64_t pllvm_builder_function_name(void *builder, uint64_t function,
                                     char *buffer, size_t capacity);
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
uint64_t pllvm_ret(uint64_t block, uint64_t value);
uint64_t pllvm_error(const char *message, size_t length);
uint64_t pllvm_verify_module(void);

} // extern "C"

#endif // PLLVM_IR_BUILDERABI_H
