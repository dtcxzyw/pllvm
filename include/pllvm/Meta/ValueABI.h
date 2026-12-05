// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_VALUEABI_H
#define PLLVM_META_VALUEABI_H

#include "pllvm/Meta/Engine.h"

#include <cstddef>
#include <cstdint>

namespace pllvm::meta {

/// Cast categories shared by the meta JIT compiler and its runtime. The values
/// are part of the internal `pllvm_meta_jit_cast` ABI.
enum class CastKind : uint32_t {
  Integer = 0,
  FloatToSignedInteger = 1,
  SignedIntegerToFloat = 2,
  FloatToFloat = 3,
  FloatToUnsignedInteger = 4,
  UnsignedIntegerToFloat = 5,
  IntegerToFloatBits = 6,
  FloatToIntegerBits = 7,
};

/// Floating-point formats the meta JIT can name in a cast.
enum class FloatKind : uint32_t {
  Half,
  BFloat,
  Float,
  Double,
  X86_FP80,
  FP128,
  PPC_FP128,
};

/// Boxes one meta value and returns an opaque handle. Handles stay valid for
/// the lifetime of the compiler process.
uint64_t boxValue(Value Value);
Value *getValue(uint64_t Handle);

} // namespace pllvm::meta

/// C ABI used by JIT-compiled meta code. Values use opaque handles; strings and
/// lists expose their data pointer and length/count as documented by T11a.
extern "C" {

uint64_t pllvmMetaValueInteger(uint64_t Value);
uint64_t pllvmMetaValueIntegerWidth(uint32_t Bits, uint64_t Value);
uint64_t pllvmMetaValueFloat(double Value);
uint64_t pllvmMetaValueString(const char *Data, size_t Length);
uint64_t pllvmMetaValueSymbol(const char *Data, size_t Length);
uint64_t pllvmMetaValueList(const uint64_t *Elements, size_t Count);
uint64_t pllvmMetaValueAggregate(const uint64_t *Elements, size_t Count);
uint64_t pllvmMetaValueHandle(uint64_t Kind, uint64_t Handle);
uint64_t pllvmMetaValueType(uint64_t Type);
uint64_t pllvmMetaValueCode(uint64_t Fragment);

uint64_t pllvmMetaValueKind(uint64_t Value);
uint64_t pllvmMetaValueIntegerData(uint64_t Value);
double pllvmMetaValueFloatData(uint64_t Value);
uint64_t pllvmMetaValueTextData(uint64_t Value);
uint64_t pllvmMetaValueTextLength(uint64_t Value);
uint64_t pllvmMetaValueElementCount(uint64_t Value);
uint64_t pllvmMetaValueElement(uint64_t Value, size_t Index);

uint64_t pllvmMetaQuoteBegin(uint64_t TemplateId);
uint64_t pllvmMetaQuoteAppend(uint64_t Quote, uint64_t Kind, const char *Text,
                              size_t Length, uint64_t Line);
uint64_t pllvmMetaQuoteSplice(uint64_t Quote, uint64_t Value, uint64_t Line);
uint64_t pllvmMetaQuoteMerge(uint64_t Quote, uint64_t Fragment);
uint64_t pllvmMetaQuoteMergeValues(uint64_t Left, uint64_t Right);
uint64_t pllvmMetaQuoteFinish(uint64_t Quote);
uint64_t pllvmMetaQuoteSize(uint64_t Quote);
uint64_t pllvmMetaQuoteText(uint64_t Quote, size_t Index, char *Buffer,
                            size_t Capacity);

} // extern "C"

#endif // PLLVM_META_VALUEABI_H
