// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/TypeParser.h"

#include "llvm/ADT/StringSwitch.h"

#include <string>

namespace pllvm {

namespace {

class Cursor {
public:
  Cursor(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end)
      : Tokens(&tokens), Current(begin), End(end) {}

  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  TokenIndex getIndex() const { return Current; }
  TokenIndex getEnd() const { return End; }
  const Token &peek(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getToken(TokenIndex(index));
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding() + static_cast<uint32_t>(offset);
    if (index > End.getRawEncoding())
      index = End.getRawEncoding();
    return Tokens->getSpelling(TokenIndex(index));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
      advance();
  }
  bool consume(TokenKind kind) {
    if (!at(kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef text) {
    if (!atKeyword(text))
      return false;
    advance();
    return true;
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

std::string parseString(Cursor &cursor) {
  if (!cursor.at(TokenKind::String))
    return {};
  llvm::StringRef spelling = cursor.spelling();
  cursor.advance();
  if (spelling.size() >= 2 && spelling.front() == '"' && spelling.back() == '"')
    return spelling.slice(1, spelling.size() - 1).str();
  return spelling.str();
}

} // namespace

bool isIntegerTypeSpelling(llvm::StringRef spelling) {
  if (!spelling.starts_with("i") || spelling.size() < 2)
    return false;
  uint64_t bits = 0;
  return !spelling.drop_front().getAsInteger(10, bits) && bits != 0;
}

bool isByteTypeSpelling(llvm::StringRef spelling) {
  if (!spelling.starts_with("b") || spelling.size() < 2)
    return false;
  uint64_t bits = 0;
  return !spelling.drop_front().getAsInteger(10, bits) && bits != 0;
}

bool isFloatTypeSpelling(llvm::StringRef spelling) {
  return llvm::StringSwitch<bool>(spelling)
      .Cases({"half", "bfloat", "float", "double", "x86_fp80", "fp128",
              "ppc_fp128"},
             true)
      .Default(false);
}

semir::FloatKind getFloatKindSpelling(llvm::StringRef name) {
  if (name == "half")
    return semir::FloatKind::Half;
  if (name == "bfloat")
    return semir::FloatKind::BFloat;
  if (name == "float")
    return semir::FloatKind::Float;
  if (name == "x86_fp80")
    return semir::FloatKind::X86_FP80;
  if (name == "fp128")
    return semir::FloatKind::FP128;
  if (name == "ppc_fp128")
    return semir::FloatKind::PPC_FP128;
  return semir::FloatKind::Double;
}

namespace {

bool isTypeStartToken(const Token &token) {
  switch (token.Kind) {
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

semir::TypeId parseType(Cursor &cursor, semir::Module &module,
                        TypeParserHost &host, unsigned depth);

semir::TypeId parseTypeAtom(Cursor &cursor, semir::Module &module,
                            TypeParserHost &host, unsigned depth) {
  if (cursor.atEnd()) {
    host.reportTypeError(DiagnosticID::err_unexpected_eof, cursor.getIndex(),
                         {});
    return module.VoidType;
  }
  TokenIndex start = cursor.getIndex();
  if (cursor.at(TokenKind::LocalName)) {
    llvm::StringRef name = cursor.spelling();
    if (name.starts_with("%"))
      name = name.drop_front();
    cursor.advance();
    semir::TypeId type = host.lookupNamedType(name, start);
    return type.isValid() ? type : module.VoidType;
  }
  if (cursor.at(TokenKind::MetaName)) {
    llvm::StringRef name = cursor.spelling();
    if (name.starts_with("$"))
      name = name.drop_front();
    cursor.advance();
    semir::TypeId binding = host.lookupTypeBinding(name);
    if (binding.isValid())
      return binding;
    host.reportTypeError(DiagnosticID::err_unknown_type, start, {name.str()});
    return module.VoidType;
  }
  if (cursor.at(TokenKind::LBracket)) {
    cursor.advance();
    uint64_t count = 0;
    if (cursor.at(TokenKind::MetaName)) {
      llvm::StringRef name = cursor.spelling();
      if (name.starts_with("$"))
        name = name.drop_front();
      cursor.advance();
      if (!host.lookupMetaInteger(name, count))
        count = 0;
    } else {
      cursor.spelling().getAsInteger(10, count);
      cursor.advance();
    }
    cursor.consumeKeyword("x");
    semir::TypeId element = parseType(cursor, module, host, depth + 1);
    cursor.consume(TokenKind::RBracket);
    return module.Types.addArray(element, count);
  }
  if (cursor.at(TokenKind::LBrace)) {
    cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> fields;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor, module, host, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBrace);
    return module.Types.addStruct(fields, false, semir::NameId());
  }
  if (cursor.at(TokenKind::Less) && cursor.peek(1).Kind == TokenKind::LBrace) {
    cursor.advance(2);
    llvm::SmallVector<semir::TypeId, 0> fields;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RBrace)) {
      fields.push_back(parseType(cursor, module, host, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RBrace);
    cursor.consume(TokenKind::Greater);
    return module.Types.addStruct(fields, true, semir::NameId());
  }
  if (cursor.at(TokenKind::Less)) {
    cursor.advance();
    bool scalable = false;
    if (cursor.atKeyword("vscale")) {
      scalable = true;
      cursor.advance();
      cursor.consumeKeyword("x");
    }
    uint64_t count = 0;
    cursor.spelling().getAsInteger(10, count);
    cursor.advance();
    cursor.consumeKeyword("x");
    semir::TypeId element = parseType(cursor, module, host, depth + 1);
    cursor.consume(TokenKind::Greater);
    return module.Types.addVector(element, count, scalable);
  }
  if (cursor.at(TokenKind::Identifier)) {
    std::string word = cursor.spelling().str();
    cursor.advance();
    if (word == "void")
      return module.VoidType;
    if (word == "label")
      return module.LabelType;
    if (word == "token")
      return module.TokenType;
    if (word == "metadata")
      return module.MetadataType;
    if (isIntegerTypeSpelling(word)) {
      uint64_t bits = 0;
      llvm::StringRef(word).drop_front().getAsInteger(10, bits);
      if (bits == 0 || bits > (1u << 23)) {
        host.reportTypeError(DiagnosticID::err_invalid_type, start, {word});
        bits = 32;
      }
      return module.Types.addInteger(static_cast<unsigned>(bits));
    }
    if (isByteTypeSpelling(word)) {
      uint64_t bits = 0;
      llvm::StringRef(word).drop_front().getAsInteger(10, bits);
      if (bits == 0 || bits > (1u << 23)) {
        host.reportTypeError(DiagnosticID::err_invalid_type, start, {word});
        bits = 8;
      }
      return module.Types.addByte(static_cast<unsigned>(bits));
    }
    if (isFloatTypeSpelling(word))
      return module.Types.addFloat(getFloatKindSpelling(word));
    if (word == "x86_amx")
      return module.Types.addX86AMX();
    if (word == "ptr") {
      unsigned addressSpace = 0;
      if (cursor.atKeyword("addrspace")) {
        cursor.advance();
        if (cursor.consume(TokenKind::LParen)) {
          uint64_t value = 0;
          cursor.spelling().getAsInteger(10, value);
          addressSpace = static_cast<unsigned>(value);
          cursor.advance();
          cursor.consume(TokenKind::RParen);
        }
      }
      return module.Types.addPointer(module.VoidType, addressSpace);
    }
    if (word == "str") {
      return module.Types.addTargetExt(module.Names.add(word), {}, {});
    }
    if (word == "list") {
      llvm::SmallVector<semir::TypeId, 0> parameters;
      if (cursor.consume(TokenKind::Less)) {
        parameters.push_back(parseType(cursor, module, host, depth + 1));
        cursor.consume(TokenKind::Greater);
      }
      return module.Types.addTargetExt(module.Names.add(word), parameters, {});
    }
    if (word == "target") {
      if (cursor.consume(TokenKind::LParen)) {
        semir::NameId name = module.Names.add(parseString(cursor));
        llvm::SmallVector<semir::TypeId, 0> parameters;
        llvm::SmallVector<uint32_t, 0> integers;
        while (cursor.consume(TokenKind::Comma)) {
          if (cursor.at(TokenKind::Integer)) {
            uint64_t value = 0;
            cursor.spelling().getAsInteger(10, value);
            integers.push_back(static_cast<uint32_t>(value));
            cursor.advance();
            continue;
          }
          parameters.push_back(parseType(cursor, module, host, depth + 1));
        }
        cursor.consume(TokenKind::RParen);
        return module.Types.addTargetExt(name, parameters, integers);
      }
    }
    semir::TypeId binding = host.lookupTypeBinding(word);
    if (binding.isValid())
      return binding;
    host.reportTypeError(DiagnosticID::err_unknown_type, start, {word});
    return module.VoidType;
  }
  host.reportTypeError(DiagnosticID::err_expected_type, start, {});
  cursor.advance();
  return module.VoidType;
}

semir::TypeId parseType(Cursor &cursor, semir::Module &module,
                        TypeParserHost &host, unsigned depth) {
  if (depth > 256) {
    host.reportTypeError(DiagnosticID::err_unsupported, cursor.getIndex(),
                         {"type nesting is too deep"});
    return module.VoidType;
  }
  semir::TypeId base = parseTypeAtom(cursor, module, host, depth);
  bool functionTypeStart = cursor.at(TokenKind::LParen) &&
                           (cursor.peek(1).Kind == TokenKind::RParen ||
                            cursor.peek(1).Kind == TokenKind::Ellipsis ||
                            isTypeStartToken(cursor.peek(1)));
  if (functionTypeStart &&
      module.Types.get(base).Kind != semir::TypeKind::Function) {
    cursor.advance();
    llvm::SmallVector<semir::TypeId, 0> params;
    bool varArg = false;
    while (!cursor.atEnd() && !cursor.at(TokenKind::RParen)) {
      if (cursor.at(TokenKind::Ellipsis)) {
        varArg = true;
        cursor.advance();
        break;
      }
      params.push_back(parseType(cursor, module, host, depth + 1));
      if (!cursor.consume(TokenKind::Comma))
        break;
    }
    cursor.consume(TokenKind::RParen);
    return module.Types.addFunction(base, params, varArg);
  }
  return base;
}

} // namespace

semir::TypeId TypeParser::parse(TokenIndex begin, TokenIndex end,
                                TokenIndex &next, unsigned depth) {
  Cursor cursor(Tokens, begin, end);
  semir::TypeId type = parseType(cursor, Module, Host, depth);
  next = cursor.getIndex();
  return type;
}

} // namespace pllvm
