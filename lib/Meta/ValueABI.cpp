// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"

#include "llvm/ADT/SmallString.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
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

TokenKind classifyText(llvm::StringRef text) {
  if (text.empty())
    return TokenKind::Identifier;
  if (text.front() == '"' || text.starts_with("c\""))
    return TokenKind::String;
  if (text.front() == '@')
    return TokenKind::GlobalName;
  if (text.front() == '%')
    return TokenKind::LocalName;
  if (text.front() == '$')
    return TokenKind::MetaName;
  if (text.front() == '!')
    return TokenKind::MetadataName;
  auto isDigit = [](char c) {
    return std::isdigit(static_cast<unsigned char>(c)) != 0;
  };
  if (isDigit(text.front()) || ((text.front() == '-' || text.front() == '+') &&
                                text.size() > 1 && isDigit(text[1])))
    return text.contains('.') || text.contains('e') || text.contains('E')
               ? TokenKind::Float
               : TokenKind::Integer;
  return TokenKind::Identifier;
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

uint64_t pllvm_meta_quote_begin(uint64_t templateId) {
  auto fragment = std::make_shared<pllvm::meta::CodeFragment>();
  fragment->TemplateId = templateId;
  pllvm::meta::fragmentStorage().push_back(std::move(fragment));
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
  piece.TemplateId = fragment->TemplateId;
  piece.TemplateSlot = static_cast<uint32_t>(fragment->Pieces.size());
  fragment->Pieces.push_back(std::move(piece));
  return 1;
}

uint64_t pllvm_meta_quote_splice(uint64_t quote, uint64_t value,
                                 uint64_t line) {
  auto *fragment = pllvm::meta::getFragment(quote);
  auto *boxed = pllvm::meta::getValue(value);
  if (!fragment || !boxed)
    return 0;
  if (boxed->Fragment) {
    pllvm::meta::CodeFragment::Piece piece;
    piece.Splice = boxed->Fragment;
    piece.SpliceIsCode = boxed->Kind == pllvm::meta::ValueKind::Code;
    piece.IsSplice = true;
    piece.SpliceKind = boxed->Kind;
    piece.Line = static_cast<uint32_t>(line);
    piece.TemplateId = fragment->TemplateId;
    piece.TemplateSlot = static_cast<uint32_t>(fragment->Pieces.size());
    fragment->Pieces.push_back(std::move(piece));
    return 1;
  }
  std::string text = boxed->Text;
  pllvm::TokenKind kind = pllvm::meta::classifyText(text);
  if (boxed->Kind == pllvm::meta::ValueKind::Integer) {
    llvm::SmallString<64> rendered;
    boxed->Integer.toString(rendered, 10, true);
    text = rendered.str().str();
    kind = pllvm::TokenKind::Integer;
  } else if (boxed->Kind == pllvm::meta::ValueKind::Float) {
    llvm::SmallString<64> rendered;
    boxed->Float.toString(rendered);
    text = rendered.str().str();
    kind = pllvm::TokenKind::Float;
  } else if (boxed->Kind == pllvm::meta::ValueKind::Null) {
    text = "null";
    kind = pllvm::TokenKind::Identifier;
  }
  if (text.empty())
    return 0;
  pllvm::meta::CodeFragment::Piece piece;
  piece.Tok.Kind = kind;
  piece.Tok.Length = static_cast<uint32_t>(text.size());
  piece.Spelling = text;
  piece.Line = static_cast<uint32_t>(line);
  piece.IsSplice = true;
  piece.SpliceKind = boxed->Kind;
  piece.TemplateId = fragment->TemplateId;
  piece.TemplateSlot = static_cast<uint32_t>(fragment->Pieces.size());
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

uint64_t pllvm_meta_quote_merge_values(uint64_t left, uint64_t right) {
  auto *lhs = pllvm::meta::getValue(left);
  auto *rhs = pllvm::meta::getValue(right);
  if (!lhs || !rhs || lhs->Kind != pllvm::meta::ValueKind::Code ||
      rhs->Kind != pllvm::meta::ValueKind::Code || !lhs->Fragment ||
      !rhs->Fragment)
    return 0;
  auto combined = std::make_shared<pllvm::meta::CodeFragment>();
  combined->Pieces.insert(combined->Pieces.end(), lhs->Fragment->Pieces.begin(),
                          lhs->Fragment->Pieces.end());
  combined->Pieces.insert(combined->Pieces.end(), rhs->Fragment->Pieces.begin(),
                          rhs->Fragment->Pieces.end());
  return pllvm::meta::boxValue(pllvm::meta::Value::code(std::move(combined)));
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
