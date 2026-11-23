// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <string>

namespace pllvm::meta {

namespace {

std::deque<Value> &valueStorage() {
  static std::deque<Value> storage;
  return storage;
}

std::deque<std::shared_ptr<CodeFragment>> &fragmentStorage() {
  static std::deque<std::shared_ptr<CodeFragment>> storage;
  return storage;
}

CodeFragment *getFragment(uint64_t handle) {
  if (handle == 0 || handle > fragmentStorage().size())
    return nullptr;
  return fragmentStorage()[handle - 1].get();
}

} // namespace

uint64_t boxValue(Value value) {
  valueStorage().push_back(std::move(value));
  return valueStorage().size();
}

Value *getValue(uint64_t handle) {
  if (handle == 0 || handle > valueStorage().size())
    return nullptr;
  return &valueStorage()[handle - 1];
}

} // namespace pllvm::meta

extern "C" {

uint64_t pllvm_meta_value_integer(uint64_t value) {
  return pllvm::meta::boxValue(
      pllvm::meta::Value::integer(llvm::APInt(64, value)));
}

uint64_t pllvm_meta_value_float(double value) {
  llvm::APFloat floating(value);
  return pllvm::meta::boxValue(pllvm::meta::Value::floating(floating));
}

uint64_t pllvm_meta_value_string(const char *data, size_t length) {
  return pllvm::meta::boxValue(pllvm::meta::Value::text(
      pllvm::meta::ValueKind::String, std::string(data ? data : "", length)));
}

uint64_t pllvm_meta_value_symbol(const char *data, size_t length) {
  return pllvm::meta::boxValue(pllvm::meta::Value::text(
      pllvm::meta::ValueKind::Symbol, std::string(data ? data : "", length)));
}

uint64_t pllvm_meta_value_list(const uint64_t *elements, size_t count) {
  std::vector<pllvm::meta::Value> values;
  values.reserve(count);
  for (size_t i = 0; i != count; ++i) {
    auto *value = pllvm::meta::getValue(elements ? elements[i] : 0);
    if (!value)
      return 0;
    values.push_back(*value);
  }
  return pllvm::meta::boxValue(pllvm::meta::Value::list(std::move(values)));
}

uint64_t pllvm_meta_value_aggregate(const uint64_t *elements, size_t count) {
  std::vector<pllvm::meta::Value> values;
  values.reserve(count);
  for (size_t i = 0; i != count; ++i) {
    auto *value = pllvm::meta::getValue(elements ? elements[i] : 0);
    if (!value)
      return 0;
    values.push_back(*value);
  }
  return pllvm::meta::boxValue(
      pllvm::meta::Value::aggregate(std::move(values)));
}

uint64_t pllvm_meta_value_handle(uint64_t kind, uint64_t handle) {
  if (kind > static_cast<uint64_t>(pllvm::meta::ValueKind::Null))
    return 0;
  return pllvm::meta::boxValue(pllvm::meta::Value::handle(
      static_cast<pllvm::meta::ValueKind>(kind), handle));
}

uint64_t pllvm_meta_value_type(uint64_t type) {
  return pllvm::meta::boxValue(
      pllvm::meta::Value::handle(pllvm::meta::ValueKind::Type, type));
}

uint64_t pllvm_meta_value_code(uint64_t fragment) {
  auto *source = pllvm::meta::getFragment(fragment);
  if (!source)
    return 0;
  return pllvm::meta::boxValue(
      pllvm::meta::Value::code(pllvm::meta::fragmentStorage()[fragment - 1]));
}

uint64_t pllvm_meta_value_kind(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed ? static_cast<uint64_t>(boxed->Kind) : 0;
}

uint64_t pllvm_meta_value_integer_data(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed && boxed->Kind == pllvm::meta::ValueKind::Integer
             ? boxed->Integer.getZExtValue()
             : 0;
}

double pllvm_meta_value_float_data(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed && boxed->Kind == pllvm::meta::ValueKind::Float
             ? boxed->Float.convertToDouble()
             : 0.0;
}

uint64_t pllvm_meta_value_text_data(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed ? reinterpret_cast<uint64_t>(boxed->Text.data()) : 0;
}

uint64_t pllvm_meta_value_text_length(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed ? boxed->Text.size() : 0;
}

uint64_t pllvm_meta_value_element_count(uint64_t value) {
  auto *boxed = pllvm::meta::getValue(value);
  return boxed ? boxed->Elements.size() : 0;
}

uint64_t pllvm_meta_value_element(uint64_t value, size_t index) {
  auto *boxed = pllvm::meta::getValue(value);
  if (!boxed || index >= boxed->Elements.size())
    return 0;
  return pllvm::meta::boxValue(boxed->Elements[index]);
}

uint64_t pllvm_meta_quote_begin(void) {
  pllvm::meta::fragmentStorage().push_back(
      std::make_shared<pllvm::meta::CodeFragment>());
  return pllvm::meta::fragmentStorage().size();
}

uint64_t pllvm_meta_quote_append(uint64_t quote, uint64_t kind,
                                 const char *text, size_t length,
                                 uint64_t line) {
  auto *fragment = pllvm::meta::getFragment(quote);
  if (!fragment)
    return 0;
  pllvm::meta::CodeFragment::Piece piece;
  piece.Tok.Kind = static_cast<pllvm::TokenKind>(kind);
  piece.Tok.Length = static_cast<uint32_t>(length);
  piece.Spelling.assign(text ? text : "", length);
  piece.Line = static_cast<uint32_t>(line);
  fragment->Pieces.push_back(std::move(piece));
  return 1;
}

uint64_t pllvm_meta_quote_splice(uint64_t quote, uint64_t value,
                                 uint64_t line) {
  auto *fragment = pllvm::meta::getFragment(quote);
  auto *boxed = pllvm::meta::getValue(value);
  if (!fragment || !boxed || !boxed->Fragment)
    return 0;
  pllvm::meta::CodeFragment::Piece piece;
  piece.Splice = boxed->Fragment;
  piece.SpliceIsCode = boxed->Kind == pllvm::meta::ValueKind::Code;
  piece.Line = static_cast<uint32_t>(line);
  fragment->Pieces.push_back(std::move(piece));
  return 1;
}

uint64_t pllvm_meta_quote_merge(uint64_t quote, uint64_t fragment) {
  auto *target = pllvm::meta::getFragment(quote);
  auto *source = pllvm::meta::getFragment(fragment);
  if (!target || !source)
    return 0;
  target->Pieces.insert(target->Pieces.end(), source->Pieces.begin(),
                        source->Pieces.end());
  return 1;
}

uint64_t pllvm_meta_quote_finish(uint64_t quote) {
  auto *fragment = pllvm::meta::getFragment(quote);
  if (!fragment)
    return 0;
  auto shared = pllvm::meta::fragmentStorage()[quote - 1];
  return pllvm::meta::boxValue(pllvm::meta::Value::code(shared));
}

uint64_t pllvm_meta_quote_size(uint64_t quote) {
  auto *fragment = pllvm::meta::getFragment(quote);
  return fragment ? fragment->Pieces.size() : 0;
}

uint64_t pllvm_meta_quote_text(uint64_t quote, size_t index, char *buffer,
                               size_t capacity) {
  auto *fragment = pllvm::meta::getFragment(quote);
  if (!fragment || index >= fragment->Pieces.size())
    return 0;
  const std::string &text = fragment->Pieces[index].Spelling;
  size_t copied = std::min(capacity, text.size());
  if (buffer && copied != 0)
    std::memcpy(buffer, text.data(), copied);
  return text.size();
}

} // extern "C"
