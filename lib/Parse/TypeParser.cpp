// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/TypeParser.h"

#include "llvm/ADT/StringSwitch.h"

#include <string>

namespace pllvm {

namespace {

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  TokenIndex getIndex() const { return Current; }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

} // namespace

static std::string parseString(TokenCursor &Cursor) {
  if (!Cursor.at(TokenKind::String))
    return {};
  llvm::StringRef Spelling = Cursor.spelling();
  Cursor.advance();
  if (Spelling.size() >= 2 && Spelling.front() == '"' && Spelling.back() == '"')
    return Spelling.slice(1, Spelling.size() - 1).str();
  return Spelling.str();
}

bool isIntegerTypeSpelling(llvm::StringRef Spelling) {
  if (!Spelling.starts_with("i") || Spelling.size() < 2)
    return false;
  uint64_t Bits = 0;
  return !Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0;
}

bool isByteTypeSpelling(llvm::StringRef Spelling) {
  if (!Spelling.starts_with("b") || Spelling.size() < 2)
    return false;
  uint64_t Bits = 0;
  return !Spelling.drop_front().getAsInteger(10, Bits) && Bits != 0;
}

bool isFloatTypeSpelling(llvm::StringRef Spelling) {
  return llvm::StringSwitch<bool>(Spelling)
      .Cases({"half", "bfloat", "float", "double", "x86_fp80", "fp128",
              "ppc_fp128"},
             true)
      .Default(false);
}

semir::FloatKind getFloatKindSpelling(llvm::StringRef Name) {
  if (Name == "half")
    return semir::FloatKind::Half;
  if (Name == "bfloat")
    return semir::FloatKind::BFloat;
  if (Name == "float")
    return semir::FloatKind::Float;
  if (Name == "x86_fp80")
    return semir::FloatKind::X86_FP80;
  if (Name == "fp128")
    return semir::FloatKind::FP128;
  if (Name == "ppc_fp128")
    return semir::FloatKind::PPC_FP128;
  return semir::FloatKind::Double;
}

/// Parses an array or vector count: an integer literal or a compile-time
/// integer constant. Anything else is reported instead of defaulting to zero.
static bool parseTypeCount(TokenCursor &Cursor, TypeParserHost &Host,
                           uint64_t &Count) {
  TokenIndex Location = Cursor.getIndex();
  llvm::StringRef Spelling = Cursor.spelling();
  if (Cursor.at(TokenKind::Integer)) {
    if (!Spelling.getAsInteger(10, Count)) {
      Cursor.advance();
      return true;
    }
    Host.reportTypeError(DiagnosticID::err_invalid_type_count, Location,
                         {Spelling.str()});
    return false;
  }
  if (Cursor.at(TokenKind::MetaName)) {
    llvm::StringRef Name = Spelling;
    if (Name.starts_with("$"))
      Name = Name.drop_front();
    Cursor.advance();
    if (Host.lookupMetaInteger(Name, Count))
      return true;
  }
  Host.reportTypeError(DiagnosticID::err_invalid_type_count, Location,
                       {Spelling.str()});
  return false;
}

static bool isTypeStartToken(const Token &Token) {
  switch (Token.Kind) {
  case TokenKind::LocalName:
  case TokenKind::MetaName:
  case TokenKind::LBrace:
  case TokenKind::LBracket:
  case TokenKind::Less:
    return true;
  case TokenKind::Identifier:
    return true;
  default:
    return false;
  }
}

static semir::TypeId parseType(TokenCursor &Cursor, semir::Module &Module,
                               TypeParserHost &Host, unsigned Depth);

static semir::TypeId parseTypeAtom(TokenCursor &Cursor, semir::Module &Module,
                                   TypeParserHost &Host, unsigned Depth) {
  if (Cursor.atEnd()) {
    Host.reportTypeError(DiagnosticID::err_unexpected_eof, Cursor.getIndex(),
                         {});
    return Module.VoidType;
  }
  TokenIndex Start = Cursor.getIndex();
  if (Cursor.at(TokenKind::LocalName)) {
    llvm::StringRef Name = Cursor.spelling();
    if (Name.starts_with("%"))
      Name = Name.drop_front();
    Cursor.advance();
    semir::TypeId Type = Host.lookupNamedType(Name, Start);
    return Type.isValid() ? Type : Module.VoidType;
  }
  if (Cursor.at(TokenKind::MetaName)) {
    llvm::StringRef Name = Cursor.spelling();
    if (Name.starts_with("$"))
      Name = Name.drop_front();
    Cursor.advance();
    semir::TypeId Binding = Host.lookupTypeBinding(Name);
    if (Binding.isValid())
      return Binding;
    Host.reportTypeError(DiagnosticID::err_unknown_type, Start, {Name.str()});
    return Module.VoidType;
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    TokenIndex NameLocation = Cursor.getIndex();
    llvm::StringRef Name = Cursor.spelling();
    if (Name.starts_with("@"))
      Name = Name.drop_front();
    Cursor.advance();
    if (!Cursor.at(TokenKind::LParen)) {
      Host.reportTypeError(DiagnosticID::err_expected_type, NameLocation, {});
      return Module.VoidType;
    }
    TokenIndex Open = Cursor.getIndex();
    unsigned ParenDepth = 0;
    TokenIndex Close;
    bool Balanced = false;
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::LParen)) {
        ++ParenDepth;
      } else if (Cursor.at(TokenKind::RParen)) {
        if (--ParenDepth == 0) {
          Close = Cursor.getIndex();
          Balanced = true;
          break;
        }
      }
      Cursor.advance();
    }
    if (!Balanced) {
      Host.reportTypeError(DiagnosticID::err_expected_token, Open,
                           {")", Cursor.spelling().str()});
      return Module.VoidType;
    }
    Cursor.advance();
    semir::TypeId Type =
        Host.evaluateMetaTypeCall(Name, NameLocation, Open, Close);
    return Type.isValid() ? Type : Module.VoidType;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Cursor.advance();
    uint64_t Count = 0;
    if (!parseTypeCount(Cursor, Host, Count))
      return Module.VoidType;
    if (!Cursor.consumeKeyword("x")) {
      Host.reportTypeError(DiagnosticID::err_expected_token, Cursor.getIndex(),
                           {"x", Cursor.spelling().str()});
      return Module.VoidType;
    }
    semir::TypeId Element = parseType(Cursor, Module, Host, Depth + 1);
    if (!Cursor.consume(TokenKind::RBracket)) {
      Host.reportTypeError(DiagnosticID::err_expected_token, Cursor.getIndex(),
                           {"]", Cursor.spelling().str()});
      return Module.VoidType;
    }
    return Module.Types.addArray(Element, Count);
  }
  if (Cursor.at(TokenKind::LBrace)) {
    Cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> Fields;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      Fields.push_back(parseType(Cursor, Module, Host, Depth + 1));
      // Field names are meaningful only on named structs, which Sema parses
      // itself. Consume a name here so literal structs nested in a named type
      // do not desynchronize the cursor.
      Cursor.consume(TokenKind::Identifier);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    return Module.Types.addStruct(Fields, false, semir::NameId());
  }
  if (Cursor.at(TokenKind::Less) && Cursor.peek(1).Kind == TokenKind::LBrace) {
    Cursor.advance(2);
    llvm::SmallVector<semir::TypeId, 0> Fields;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      Fields.push_back(parseType(Cursor, Module, Host, Depth + 1));
      Cursor.consume(TokenKind::Identifier);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    Cursor.consume(TokenKind::Greater);
    return Module.Types.addStruct(Fields, true, semir::NameId());
  }
  if (Cursor.at(TokenKind::Less)) {
    Cursor.advance();
    bool Scalable = false;
    if (Cursor.atKeyword("vscale")) {
      Scalable = true;
      Cursor.advance();
      if (!Cursor.consumeKeyword("x")) {
        Host.reportTypeError(DiagnosticID::err_expected_token,
                             Cursor.getIndex(), {"x", Cursor.spelling().str()});
        return Module.VoidType;
      }
    }
    uint64_t Count = 0;
    if (!parseTypeCount(Cursor, Host, Count))
      return Module.VoidType;
    if (!Cursor.consumeKeyword("x")) {
      Host.reportTypeError(DiagnosticID::err_expected_token, Cursor.getIndex(),
                           {"x", Cursor.spelling().str()});
      return Module.VoidType;
    }
    semir::TypeId Element = parseType(Cursor, Module, Host, Depth + 1);
    if (!Cursor.consume(TokenKind::Greater)) {
      Host.reportTypeError(DiagnosticID::err_expected_token, Cursor.getIndex(),
                           {">", Cursor.spelling().str()});
      return Module.VoidType;
    }
    return Module.Types.addVector(Element, Count, Scalable);
  }
  if (Cursor.at(TokenKind::Identifier)) {
    llvm::StringRef Word = Cursor.spelling();
    Cursor.advance();
    if (Word == "void")
      return Module.VoidType;
    if (Word == "label")
      return Module.LabelType;
    if (Word == "token")
      return Module.TokenType;
    if (Word == "metadata")
      return Module.MetadataType;
    if (isIntegerTypeSpelling(Word)) {
      uint64_t Bits = 0;
      Word.drop_front().getAsInteger(10, Bits);
      if (Bits == 0 || Bits > (1u << 23)) {
        Host.reportTypeError(DiagnosticID::err_invalid_type, Start,
                             {Word.str()});
        Bits = 32;
      }
      return Module.Types.addInteger(static_cast<unsigned>(Bits));
    }
    if (isByteTypeSpelling(Word)) {
      uint64_t Bits = 0;
      Word.drop_front().getAsInteger(10, Bits);
      if (Bits == 0 || Bits > (1u << 23)) {
        Host.reportTypeError(DiagnosticID::err_invalid_type, Start,
                             {Word.str()});
        Bits = 8;
      }
      return Module.Types.addByte(static_cast<unsigned>(Bits));
    }
    if (isFloatTypeSpelling(Word))
      return Module.Types.addFloat(getFloatKindSpelling(Word));
    if (Word == "x86_amx")
      return Module.Types.addX86AMX();
    if (Word == "ptr") {
      unsigned AddressSpace = 0;
      if (Cursor.atKeyword("addrspace")) {
        Cursor.advance();
        if (Cursor.consume(TokenKind::LParen)) {
          uint64_t Value = 0;
          Cursor.spelling().getAsInteger(10, Value);
          AddressSpace = static_cast<unsigned>(Value);
          Cursor.advance();
          Cursor.consume(TokenKind::RParen);
        }
      }
      return Module.Types.addPointer(AddressSpace);
    }
    if (Word == "str") {
      return Module.Types.addTargetExt(Module.Names.add(Word), {}, {});
    }
    if (Word == "list") {
      llvm::SmallVector<semir::TypeId, 0> Parameters;
      if (Cursor.consume(TokenKind::Less)) {
        Parameters.push_back(parseType(Cursor, Module, Host, Depth + 1));
        Cursor.consume(TokenKind::Greater);
      }
      return Module.Types.addTargetExt(Module.Names.add(Word), Parameters, {});
    }
    if (Word == "target") {
      if (Cursor.consume(TokenKind::LParen)) {
        semir::NameId Name = Module.Names.add(parseString(Cursor));
        llvm::SmallVector<semir::TypeId, 0> Parameters;
        llvm::SmallVector<uint32_t, 0> Integers;
        while (Cursor.consume(TokenKind::Comma)) {
          if (Cursor.at(TokenKind::Integer)) {
            uint64_t Value = 0;
            Cursor.spelling().getAsInteger(10, Value);
            Integers.push_back(static_cast<uint32_t>(Value));
            Cursor.advance();
            continue;
          }
          Parameters.push_back(parseType(Cursor, Module, Host, Depth + 1));
        }
        Cursor.consume(TokenKind::RParen);
        return Module.Types.addTargetExt(Name, Parameters, Integers);
      }
    }
    semir::TypeId Binding = Host.lookupTypeBinding(Word);
    if (Binding.isValid())
      return Binding;
    Host.reportTypeError(DiagnosticID::err_unknown_type, Start, {Word.str()});
    return Module.VoidType;
  }
  Host.reportTypeError(DiagnosticID::err_expected_type, Start, {});
  Cursor.advance();
  return Module.VoidType;
}

static semir::TypeId parseType(TokenCursor &Cursor, semir::Module &Module,
                               TypeParserHost &Host, unsigned Depth) {
  if (Depth > 256) {
    Host.reportTypeError(DiagnosticID::err_unsupported, Cursor.getIndex(),
                         {"type nesting is too deep"});
    return Module.VoidType;
  }
  semir::TypeId Base = parseTypeAtom(Cursor, Module, Host, Depth);
  bool FunctionTypeStart = Cursor.at(TokenKind::LParen) &&
                           (Cursor.peek(1).Kind == TokenKind::RParen ||
                            Cursor.peek(1).Kind == TokenKind::Ellipsis ||
                            isTypeStartToken(Cursor.peek(1)));
  if (FunctionTypeStart &&
      Module.Types.get(Base).Kind != semir::TypeKind::Function) {
    Cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> Params;
    bool VarArg = false;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
      if (Cursor.at(TokenKind::Ellipsis)) {
        VarArg = true;
        Cursor.advance();
        break;
      }
      Params.push_back(parseType(Cursor, Module, Host, Depth + 1));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RParen);
    return Module.Types.addFunction(Base, Params, VarArg);
  }
  return Base;
}

semir::TypeId TypeParser::parse(TokenIndex Begin, TokenIndex End,
                                TokenIndex &Next, unsigned Depth) {
  TokenCursor Cursor(Tokens, Begin, End);
  semir::TypeId Type = parseType(Cursor, Module, Host, Depth);
  Next = Cursor.getIndex();
  return Type;
}

} // namespace pllvm
