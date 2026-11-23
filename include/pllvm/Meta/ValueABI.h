// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_VALUEABI_H
#define PLLVM_META_VALUEABI_H

#include "pllvm/Meta/Engine.h"

#include <cstddef>
#include <cstdint>

namespace pllvm::meta {

/// Boxes one meta value and returns an opaque handle. Handles stay valid for
/// the lifetime of the compiler process.
uint64_t boxValue(Value value);
Value *getValue(uint64_t handle);

} // namespace pllvm::meta

/// C ABI used by JIT-compiled meta code. Values use opaque handles; strings and
/// lists expose their data pointer and length/count as documented by T11a.
extern "C" {

uint64_t pllvm_meta_value_integer(uint64_t value);
uint64_t pllvm_meta_value_float(double value);
uint64_t pllvm_meta_value_string(const char *data, size_t length);
uint64_t pllvm_meta_value_symbol(const char *data, size_t length);
uint64_t pllvm_meta_value_list(const uint64_t *elements, size_t count);
uint64_t pllvm_meta_value_aggregate(const uint64_t *elements, size_t count);
uint64_t pllvm_meta_value_handle(uint64_t kind, uint64_t handle);
uint64_t pllvm_meta_value_type(uint64_t type);
uint64_t pllvm_meta_value_code(uint64_t fragment);

uint64_t pllvm_meta_value_kind(uint64_t value);
uint64_t pllvm_meta_value_integer_data(uint64_t value);
double pllvm_meta_value_float_data(uint64_t value);
uint64_t pllvm_meta_value_text_data(uint64_t value);
uint64_t pllvm_meta_value_text_length(uint64_t value);
uint64_t pllvm_meta_value_element_count(uint64_t value);
uint64_t pllvm_meta_value_element(uint64_t value, size_t index);

uint64_t pllvm_meta_quote_begin(uint64_t templateId);
uint64_t pllvm_meta_quote_append(uint64_t quote, uint64_t kind,
                                 const char *text, size_t length,
                                 uint64_t line);
uint64_t pllvm_meta_quote_splice(uint64_t quote, uint64_t value, uint64_t line);
uint64_t pllvm_meta_quote_merge(uint64_t quote, uint64_t fragment);
uint64_t pllvm_meta_quote_merge_values(uint64_t left, uint64_t right);
uint64_t pllvm_meta_quote_finish(uint64_t quote);
uint64_t pllvm_meta_quote_size(uint64_t quote);
uint64_t pllvm_meta_quote_text(uint64_t quote, size_t index, char *buffer,
                               size_t capacity);

} // extern "C"

#endif // PLLVM_META_VALUEABI_H
