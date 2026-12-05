// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringExtras.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>

namespace pllvm::meta {

static std::deque<Value> &valueStorage() {
  static std::deque<Value> Storage;
  return Storage;
}

static std::deque<std::shared_ptr<CodeFragment>> &fragmentStorage() {
  static std::deque<std::shared_ptr<CodeFragment>> Storage;
  return Storage;
}

static CodeFragment *getFragment(uint64_t Handle) {
  if (Handle == 0 || Handle > fragmentStorage().size())
    return nullptr;
  return fragmentStorage()[Handle - 1].get();
}

static TokenKind classifyText(llvm::StringRef Text) {
  if (Text.empty())
    return TokenKind::Identifier;
  if (Text.front() == '"' || Text.starts_with("c\""))
    return TokenKind::String;
  if (Text.front() == '@')
    return TokenKind::GlobalName;
  if (Text.front() == '%')
    return TokenKind::LocalName;
  if (Text.front() == '$')
    return TokenKind::MetaName;
  if (Text.front() == '!')
    return TokenKind::MetadataName;
  if (llvm::isDigit(Text.front()) ||
      ((Text.front() == '-' || Text.front() == '+') && Text.size() > 1 &&
       llvm::isDigit(Text[1])))
    return Text.contains('.') || Text.contains('e') || Text.contains('E')
               ? TokenKind::Float
               : TokenKind::Integer;
  return TokenKind::Identifier;
}

uint64_t boxValue(Value Value) {
  valueStorage().push_back(std::move(Value));
  return valueStorage().size();
}

Value *getValue(uint64_t Handle) {
  if (Handle == 0 || Handle > valueStorage().size())
    return nullptr;
  return &valueStorage()[Handle - 1];
}

} // namespace pllvm::meta

extern "C" {

uint64_t pllvmMetaValueInteger(uint64_t Value) {
  return pllvm::meta::boxValue(
      pllvm::meta::Value::integer(llvm::APInt(64, Value)));
}

uint64_t pllvmMetaValueIntegerWidth(uint32_t Bits, uint64_t Value) {
  return pllvm::meta::boxValue(
      pllvm::meta::Value::integer(llvm::APInt(Bits == 0 ? 64 : Bits, Value)));
}

uint64_t pllvmMetaValueFloat(double Value) {
  llvm::APFloat Floating(Value);
  return pllvm::meta::boxValue(pllvm::meta::Value::floating(Floating));
}

uint64_t pllvmMetaValueString(const char *Data, size_t Length) {
  return pllvm::meta::boxValue(pllvm::meta::Value::text(
      pllvm::meta::ValueKind::String, std::string(Data ? Data : "", Length)));
}

uint64_t pllvmMetaValueSymbol(const char *Data, size_t Length) {
  return pllvm::meta::boxValue(pllvm::meta::Value::text(
      pllvm::meta::ValueKind::Symbol, std::string(Data ? Data : "", Length)));
}

uint64_t pllvmMetaValueList(const uint64_t *Elements, size_t Count) {
  std::vector<pllvm::meta::Value> Values;
  Values.reserve(Count);
  for (size_t I = 0; I != Count; ++I) {
    auto *Value = pllvm::meta::getValue(Elements ? Elements[I] : 0);
    if (!Value)
      return 0;
    Values.push_back(*Value);
  }
  return pllvm::meta::boxValue(pllvm::meta::Value::list(std::move(Values)));
}

uint64_t pllvmMetaValueAggregate(const uint64_t *Elements, size_t Count) {
  std::vector<pllvm::meta::Value> Values;
  Values.reserve(Count);
  for (size_t I = 0; I != Count; ++I) {
    auto *Value = pllvm::meta::getValue(Elements ? Elements[I] : 0);
    if (!Value)
      return 0;
    Values.push_back(*Value);
  }
  return pllvm::meta::boxValue(
      pllvm::meta::Value::aggregate(std::move(Values)));
}

uint64_t pllvmMetaValueHandle(uint64_t Kind, uint64_t Handle) {
  if (Kind > static_cast<uint64_t>(pllvm::meta::ValueKind::Null))
    return 0;
  switch (static_cast<pllvm::meta::ValueKind>(Kind)) {
  case pllvm::meta::ValueKind::Type:
  case pllvm::meta::ValueKind::InsertionPoint:
  case pllvm::meta::ValueKind::Module:
  case pllvm::meta::ValueKind::Function:
  case pllvm::meta::ValueKind::Global:
  case pllvm::meta::ValueKind::Block:
  case pllvm::meta::ValueKind::Value:
  case pllvm::meta::ValueKind::Attribute:
  case pllvm::meta::ValueKind::Metadata:
  case pllvm::meta::ValueKind::DebugMetadata:
  case pllvm::meta::ValueKind::Alias:
    break;
  case pllvm::meta::ValueKind::Void:
  case pllvm::meta::ValueKind::Integer:
  case pllvm::meta::ValueKind::Float:
  case pllvm::meta::ValueKind::Aggregate:
  case pllvm::meta::ValueKind::String:
  case pllvm::meta::ValueKind::Symbol:
  case pllvm::meta::ValueKind::Code:
  case pllvm::meta::ValueKind::List:
  case pllvm::meta::ValueKind::Null:
    return 0;
  }
  return pllvm::meta::boxValue(pllvm::meta::Value::handle(
      static_cast<pllvm::meta::ValueKind>(Kind), Handle));
}

uint64_t pllvmMetaValueType(uint64_t Type) {
  return pllvm::meta::boxValue(
      pllvm::meta::Value::handle(pllvm::meta::ValueKind::Type, Type));
}

uint64_t pllvmMetaValueCode(uint64_t Fragment) {
  auto *Source = pllvm::meta::getFragment(Fragment);
  if (!Source)
    return 0;
  return pllvm::meta::boxValue(
      pllvm::meta::Value::code(pllvm::meta::fragmentStorage()[Fragment - 1]));
}

uint64_t pllvmMetaValueKind(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed ? static_cast<uint64_t>(Boxed->Kind) : 0;
}

uint64_t pllvmMetaValueIntegerData(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed && Boxed->Kind == pllvm::meta::ValueKind::Integer
             ? Boxed->Integer.getLimitedValue()
             : 0;
}

double pllvmMetaValueFloatData(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed && Boxed->Kind == pllvm::meta::ValueKind::Float
             ? Boxed->Float.convertToDouble()
             : 0.0;
}

uint64_t pllvmMetaValueTextData(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed ? reinterpret_cast<uint64_t>(Boxed->Text.data()) : 0;
}

uint64_t pllvmMetaValueTextLength(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed ? Boxed->Text.size() : 0;
}

uint64_t pllvmMetaValueElementCount(uint64_t Value) {
  auto *Boxed = pllvm::meta::getValue(Value);
  return Boxed ? Boxed->Elements.size() : 0;
}

uint64_t pllvmMetaValueElement(uint64_t Value, size_t Index) {
  auto *Boxed = pllvm::meta::getValue(Value);
  if (!Boxed || Index >= Boxed->Elements.size())
    return 0;
  return pllvm::meta::boxValue(Boxed->Elements[Index]);
}

uint64_t pllvmMetaQuoteBegin(uint64_t TemplateId) {
  auto Fragment = std::make_shared<pllvm::meta::CodeFragment>();
  Fragment->TemplateId = TemplateId;
  pllvm::meta::fragmentStorage().push_back(std::move(Fragment));
  return pllvm::meta::fragmentStorage().size();
}

uint64_t pllvmMetaQuoteAppend(uint64_t Quote, uint64_t Kind, const char *Text,
                              size_t Length, uint64_t Line) {
  auto *Fragment = pllvm::meta::getFragment(Quote);
  if (!Fragment || Kind > static_cast<uint64_t>(pllvm::TokenKind::Underscore))
    return 0;
  pllvm::meta::CodeFragment::Piece Piece;
  Piece.Tok.Kind = static_cast<pllvm::TokenKind>(Kind);
  Piece.Tok.Length = static_cast<uint32_t>(Length);
  Piece.Spelling.assign(Text ? Text : "", Length);
  Piece.Line = static_cast<uint32_t>(Line);
  Piece.TemplateId = Fragment->TemplateId;
  Piece.TemplateSlot = static_cast<uint32_t>(Fragment->Pieces.size());
  Fragment->Pieces.push_back(std::move(Piece));
  return 1;
}

uint64_t pllvmMetaQuoteSplice(uint64_t Quote, uint64_t Value, uint64_t Line) {
  auto *Fragment = pllvm::meta::getFragment(Quote);
  auto *Boxed = pllvm::meta::getValue(Value);
  if (!Fragment || !Boxed)
    return 0;
  if (Boxed->Fragment) {
    pllvm::meta::CodeFragment::Piece Piece;
    Piece.Splice = Boxed->Fragment;
    Piece.SpliceIsCode = Boxed->Kind == pllvm::meta::ValueKind::Code;
    Piece.IsSplice = true;
    Piece.SpliceKind = Boxed->Kind;
    Piece.Line = static_cast<uint32_t>(Line);
    Piece.TemplateId = Fragment->TemplateId;
    Piece.TemplateSlot = static_cast<uint32_t>(Fragment->Pieces.size());
    Fragment->Pieces.push_back(std::move(Piece));
    return 1;
  }
  llvm::StringRef Text = Boxed->Text;
  pllvm::TokenKind Kind = pllvm::TokenKind::Identifier;
  llvm::SmallString<64> Rendered;
  if (Boxed->Kind == pllvm::meta::ValueKind::Integer) {
    Boxed->Integer.toString(Rendered, 10, true);
    Text = Rendered;
    Kind = pllvm::TokenKind::Integer;
  } else if (Boxed->Kind == pllvm::meta::ValueKind::Float) {
    Boxed->Float.toString(Rendered);
    Text = Rendered;
    Kind = pllvm::TokenKind::Float;
  } else if (Boxed->Kind == pllvm::meta::ValueKind::String) {
    // A string splice is a string literal, not an identifier that happens to
    // start with the text. String constants resolved by the expander already
    // carry their quotes.
    if (Text.starts_with("\"") || Text.starts_with("c\"")) {
      Kind = Text.starts_with("c\"") ? pllvm::TokenKind::CString
                                     : pllvm::TokenKind::String;
    } else {
      llvm::raw_svector_ostream Stream(Rendered);
      Stream << '"';
      llvm::printEscapedString(Text, Stream);
      Stream << '"';
      Text = Rendered;
      Kind = pllvm::TokenKind::String;
    }
  } else if (Boxed->Kind == pllvm::meta::ValueKind::Null) {
    Text = "null";
  } else {
    Kind = pllvm::meta::classifyText(Text);
  }
  if (Text.empty())
    return 0;
  pllvm::meta::CodeFragment::Piece Piece;
  Piece.Tok.Kind = Kind;
  Piece.Tok.Length = static_cast<uint32_t>(Text.size());
  Piece.Spelling.assign(Text.begin(), Text.end());
  Piece.Line = static_cast<uint32_t>(Line);
  Piece.IsSplice = true;
  Piece.SpliceKind = Boxed->Kind;
  Piece.TemplateId = Fragment->TemplateId;
  Piece.TemplateSlot = static_cast<uint32_t>(Fragment->Pieces.size());
  Fragment->Pieces.push_back(std::move(Piece));
  return 1;
}

uint64_t pllvmMetaQuoteMerge(uint64_t Quote, uint64_t Fragment) {
  auto *Target = pllvm::meta::getFragment(Quote);
  auto *Source = pllvm::meta::getFragment(Fragment);
  if (!Target || !Source)
    return 0;
  Target->Pieces.reserve(Target->Pieces.size() + Source->Pieces.size());
  Target->Pieces.insert(Target->Pieces.end(), Source->Pieces.begin(),
                        Source->Pieces.end());
  return 1;
}

uint64_t pllvmMetaQuoteMergeValues(uint64_t Left, uint64_t Right) {
  auto *Lhs = pllvm::meta::getValue(Left);
  auto *Rhs = pllvm::meta::getValue(Right);
  if (!Lhs || !Rhs || Lhs->Kind != pllvm::meta::ValueKind::Code ||
      Rhs->Kind != pllvm::meta::ValueKind::Code || !Lhs->Fragment ||
      !Rhs->Fragment)
    return 0;
  auto Combined = std::make_shared<pllvm::meta::CodeFragment>();
  Combined->Pieces.reserve(Lhs->Fragment->Pieces.size() +
                           Rhs->Fragment->Pieces.size());
  Combined->Pieces.insert(Combined->Pieces.end(), Lhs->Fragment->Pieces.begin(),
                          Lhs->Fragment->Pieces.end());
  Combined->Pieces.insert(Combined->Pieces.end(), Rhs->Fragment->Pieces.begin(),
                          Rhs->Fragment->Pieces.end());
  return pllvm::meta::boxValue(pllvm::meta::Value::code(std::move(Combined)));
}

uint64_t pllvmMetaQuoteFinish(uint64_t Quote) {
  auto *Fragment = pllvm::meta::getFragment(Quote);
  if (!Fragment)
    return 0;
  auto Shared = pllvm::meta::fragmentStorage()[Quote - 1];
  return pllvm::meta::boxValue(pllvm::meta::Value::code(Shared));
}

uint64_t pllvmMetaQuoteSize(uint64_t Quote) {
  auto *Fragment = pllvm::meta::getFragment(Quote);
  return Fragment ? Fragment->Pieces.size() : 0;
}

uint64_t pllvmMetaQuoteText(uint64_t Quote, size_t Index, char *Buffer,
                            size_t Capacity) {
  auto *Fragment = pllvm::meta::getFragment(Quote);
  if (!Fragment || Index >= Fragment->Pieces.size())
    return 0;
  const std::string &Text = Fragment->Pieces[Index].Spelling;
  size_t Copied = std::min(Capacity, Text.size());
  if (Buffer && Copied != 0)
    std::memcpy(Buffer, Text.data(), Copied);
  return Text.size();
}

} // extern "C"
