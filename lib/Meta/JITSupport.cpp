// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <string>

extern "C" {
uint64_t pllvmMetaJitPendingError(char *Buffer, size_t Capacity);
}

namespace pllvm::meta {

std::string takePendingMetaJitError() {
  size_t Length = static_cast<size_t>(pllvmMetaJitPendingError(nullptr, 0));
  if (Length == 0)
    return {};
  std::string Message(Length + 1, '\0');
  pllvmMetaJitPendingError(Message.data(), Message.size());
  Message.resize(Length);
  return Message;
}

llvm::StringRef stripSigil(llvm::StringRef Spelling) {
  if (!Spelling.empty() && (Spelling.front() == '@' ||
                            Spelling.front() == '%' || Spelling.front() == '$'))
    Spelling = Spelling.drop_front();
  return Spelling;
}

bool parseIntegerLiteral(llvm::StringRef Text, unsigned Width,
                         llvm::APInt &Value) {
  bool Negative = Text.consume_front("-");
  if (!Negative)
    Text.consume_front("+");
  unsigned Radix = 10;
  if (Text.consume_front("u0x") || Text.consume_front("s0x") ||
      Text.consume_front("u0X") || Text.consume_front("s0X") ||
      Text.consume_front("0x") || Text.consume_front("0X"))
    Radix = 16;
  uint64_t Magnitude = 0;
  if (Text.empty() || Text.getAsInteger(Radix, Magnitude))
    return false;
  Value = llvm::APInt(Width ? Width : 64, Magnitude,
                      /*isSigned=*/false, /*implicitTrunc=*/true);
  if (Negative)
    Value = -Value;
  return true;
}

bool floatKindForName(llvm::StringRef Name, unsigned &Kind) {
  if (Name == "half")
    Kind = static_cast<unsigned>(FloatKind::Half);
  else if (Name == "bfloat")
    Kind = static_cast<unsigned>(FloatKind::BFloat);
  else if (Name == "float")
    Kind = static_cast<unsigned>(FloatKind::Float);
  else if (Name == "double")
    Kind = static_cast<unsigned>(FloatKind::Double);
  else if (Name == "x86_fp80")
    Kind = static_cast<unsigned>(FloatKind::X86_FP80);
  else if (Name == "fp128")
    Kind = static_cast<unsigned>(FloatKind::FP128);
  else if (Name == "ppc_fp128")
    Kind = static_cast<unsigned>(FloatKind::PPC_FP128);
  else
    return false;
  return true;
}

bool integerTypeBits(llvm::StringRef Name, unsigned &Bits) {
  if (!Name.starts_with("i") || Name.size() == 1)
    return false;
  uint64_t Width = 0;
  if (Name.drop_front().getAsInteger(10, Width) || Width == 0)
    return false;
  Bits = static_cast<unsigned>(Width);
  return true;
}

void appendDefinitionKey(llvm::SmallVectorImpl<char> &Key,
                         const FunctionDefinition &Definition) {
  llvm::raw_svector_ostream Stream(Key);
  Stream << reinterpret_cast<uintptr_t>(Definition.Tokens) << ':'
         << Definition.BodyOpen.getRawEncoding() << ':'
         << Definition.BodyClose.getRawEncoding() << ':'
         << Definition.ParamsBegin.getRawEncoding() << ':'
         << Definition.ParamsEnd.getRawEncoding() << ':'
         << static_cast<unsigned>(Definition.ReturnKind) << ':'
         << Definition.ReturnBits << ':' << Definition.AccumulateQuoteStatements
         << ':';
  for (const Parameter &Parameter : Definition.Parameters)
    Stream << Parameter.Name.size() << ',' << Parameter.Name << ','
           << static_cast<unsigned>(Parameter.ParamKind) << ','
           << Parameter.Bits << ','
           << static_cast<unsigned>(Parameter.HandleKind) << ';';
  Stream << '|';
  for (const auto &Template : Definition.QuoteTemplates)
    Stream << Template.first << '=' << Template.second << ';';
}

} // namespace pllvm::meta
