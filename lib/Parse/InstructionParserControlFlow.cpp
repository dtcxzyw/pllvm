// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include "llvm/ADT/StringSwitch.h"

#include <string>
#include <utility>

namespace pllvm::detail {
bool InstructionParserImpl::parseControlFlow() {
  if (OpcodeName == "#") {
    TokenIndex KindToken = Cursor.getIndex();
    if (!Cursor.at(TokenKind::Identifier)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, KindToken,
                               {"expected a debug record kind after '#'"});
      return true;
    }
    llvm::StringRef Kind = Cursor.spelling();
    Cursor.advance();
    if (!Cursor.consume(TokenKind::LParen)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction, KindToken,
                               {"expected '(' after the debug record kind"});
      return true;
    }
    semir::Opcode RecordKind;
    if (Kind == "dbg_value")
      RecordKind = semir::Opcode::DbgValue;
    else if (Kind == "dbg_declare")
      RecordKind = semir::Opcode::DbgDeclare;
    else if (Kind == "dbg_label")
      RecordKind = semir::Opcode::DbgLabel;
    else {
      Context.Host.reportError(DiagnosticID::err_unsupported_construct,
                               KindToken,
                               {"debug record '#" + Kind.str() + "'"});
      return true;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (RecordKind == semir::Opcode::DbgLabel) {
      Operands.push_back(parseInstructionValue(Context.Module.MetadataType));
    } else {
      Operands.push_back(parseInstructionTypedValue().second);
      if (!Cursor.consume(TokenKind::Comma)) {
        Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                                 Cursor.getIndex(),
                                 {"expected ',' in a debug record"});
        return true;
      }
      Operands.push_back(parseInstructionValue(Context.Module.MetadataType));
      if (!Cursor.consume(TokenKind::Comma)) {
        Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                                 Cursor.getIndex(),
                                 {"expected ',' in a debug record"});
        return true;
      }
      Operands.push_back(parseInstructionValue(Context.Module.MetadataType));
    }
    if (!Cursor.consume(TokenKind::Comma)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected the debug record location"});
      return true;
    }
    Operands.push_back(parseInstructionValue(Context.Module.MetadataType));
    if (!Cursor.consume(TokenKind::RParen)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected ')' after a debug record"});
      return true;
    }
    InstructionEmission &Inst =
        add(RecordKind, Context.Module.VoidType, Operands);
    if (!Inst.Metadata.empty())
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, KindToken,
          {"debug records do not accept metadata attachments"});
    // The record arguments are operands, not instruction attachments.
    Inst.Metadata.clear();
    Inst.MetadataRanges.clear();
    return true;
  }

  if (OpcodeName == "ret") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (!Cursor.atKeyword("void")) {
      Operands.push_back(parseInstructionTypedValue().second);
    } else {
      Cursor.advance();
    }
    add(semir::Opcode::Ret, Context.Module.VoidType, Operands);
    return true;
  }
  if (OpcodeName == "br") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    bool Conditional = false;
    if (Cursor.atKeyword("label")) {
      Cursor.advance();
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
    } else {
      Conditional = true;
      semir::TypeId ConditionType = parseInstructionType();
      Operands.push_back(parseInstructionValue(ConditionType));
      Cursor.consume(TokenKind::Comma);
      Cursor.consumeKeyword("label");
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
      Cursor.consume(TokenKind::Comma);
      Cursor.consumeKeyword("label");
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
    }
    InstructionEmission &Inst =
        add(semir::Opcode::Br, Context.Module.VoidType, Operands);
    Inst.Extra0 = Conditional ? 1 : 0;
    return true;
  }
  if (OpcodeName == "switch") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    semir::TypeId ConditionType = parseInstructionType();
    Operands.push_back(parseInstructionValue(ConditionType));
    Cursor.consume(TokenKind::Comma);
    Cursor.consumeKeyword("label");
    Operands.push_back(parseInstructionValue(Context.Module.LabelType));
    uint32_t CaseCount = 0;
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        semir::TypeId CaseType = parseInstructionType();
        Operands.push_back(parseInstructionValue(CaseType));
        Cursor.consume(TokenKind::Comma);
        Cursor.consumeKeyword("label");
        Operands.push_back(parseInstructionValue(Context.Module.LabelType));
        ++CaseCount;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    InstructionEmission &Inst =
        add(semir::Opcode::Switch, Context.Module.VoidType, Operands);
    Inst.Extra0 = CaseCount;
    return true;
  }
  if (OpcodeName == "unreachable") {
    add(semir::Opcode::Unreachable, Context.Module.VoidType, {});
    return true;
  }
  if (OpcodeName == "indirectbr") {
    semir::TypeId PointerType = parseInstructionType();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(parseInstructionValue(PointerType));
    if (Cursor.consume(TokenKind::Comma) &&
        Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.atKeyword("label"))
          Cursor.advance();
        Operands.push_back(parseInstructionValue(Context.Module.LabelType));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    add(semir::Opcode::IndirectBr, Context.Module.VoidType, Operands);
    return true;
  }
  if (OpcodeName == "va_arg") {
    semir::TypeId PointerType = parseInstructionType();
    semir::ValueId Pointer = parseInstructionValue(PointerType);
    Cursor.consume(TokenKind::Comma);
    semir::TypeId ResultType = parseInstructionType();
    add(semir::Opcode::VAArg, ResultType, {Pointer});
    return true;
  }
  if (OpcodeName == "catchswitch") {
    Cursor.consumeKeyword("within");
    bool HasParent = !Cursor.atKeyword("none");
    semir::ValueId Parent;
    if (HasParent)
      Parent = parseInstructionValue(Context.Module.TokenType);
    else
      Cursor.advance();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (HasParent)
      Operands.push_back(Parent);
    unsigned Handlers = 0;
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.atKeyword("label"))
          Cursor.advance();
        Operands.push_back(parseInstructionValue(Context.Module.LabelType));
        ++Handlers;
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    Cursor.consumeKeyword("unwind");
    bool HasUnwind = Cursor.consumeKeyword("label");
    if (!HasUnwind) {
      Cursor.consumeKeyword("to");
      Cursor.consumeKeyword("caller");
    }
    if (HasUnwind)
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
    InstructionEmission &Added =
        add(semir::Opcode::CatchSwitch, Context.Module.TokenType, Operands);
    Added.Extra0 = HasParent ? 1 : 0;
    Added.Extra1 = Handlers;
    Added.Extra2 = HasUnwind ? 1 : 0;
    return true;
  }
  if (OpcodeName == "catchpad" || OpcodeName == "cleanuppad") {
    Cursor.consumeKeyword("within");
    bool HasParent = !Cursor.atKeyword("none");
    semir::ValueId Parent;
    if (HasParent)
      Parent = parseInstructionValue(Context.Module.TokenType);
    else
      Cursor.advance();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    if (HasParent)
      Operands.push_back(Parent);
    if (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        auto Argument = parseInstructionTypedValue();
        Operands.push_back(Argument.second);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    }
    InstructionEmission &Added =
        add(OpcodeName == "catchpad" ? semir::Opcode::CatchPad
                                     : semir::Opcode::CleanupPad,
            Context.Module.TokenType, Operands);
    Added.Extra0 = HasParent ? 1 : 0;
    return true;
  }
  if (OpcodeName == "catchret") {
    Cursor.consumeKeyword("from");
    semir::ValueId Pad = parseInstructionValue(Context.Module.TokenType);
    Cursor.consumeKeyword("to");
    Cursor.consumeKeyword("label");
    semir::ValueId Destination =
        parseInstructionValue(Context.Module.LabelType);
    add(semir::Opcode::CatchRet, Context.Module.VoidType, {Pad, Destination});
    return true;
  }
  if (OpcodeName == "cleanupret") {
    Cursor.consumeKeyword("from");
    semir::ValueId Pad = parseInstructionValue(Context.Module.TokenType);
    Cursor.consumeKeyword("unwind");
    bool HasUnwind = Cursor.consumeKeyword("label");
    if (!HasUnwind) {
      if (Cursor.consumeKeyword("to"))
        Cursor.consumeKeyword("caller");
    }
    llvm::SmallVector<semir::ValueId, 4> Operands = {Pad};
    if (HasUnwind)
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
    InstructionEmission &Added =
        add(semir::Opcode::CleanupRet, Context.Module.VoidType, Operands);
    Added.Extra0 = HasUnwind ? 1 : 0;
    return true;
  }

  if (OpcodeName == "resume") {
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(parseInstructionTypedValue().second);
    add(semir::Opcode::Resume, Context.Module.VoidType, Operands);
    return true;
  }
  if (OpcodeName == "landingpad") {
    semir::TypeId Type = parseInstructionType();
    bool Cleanup = false;
    if (Cursor.atKeyword("cleanup")) {
      Cleanup = true;
      Cursor.advance();
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    llvm::SmallVector<unsigned, 4> ClauseKinds;
    while (Cursor.atKeyword("catch") || Cursor.atKeyword("filter")) {
      bool Filter = Cursor.atKeyword("filter");
      Cursor.advance();
      Operands.push_back(parseInstructionTypedValue().second);
      ClauseKinds.push_back(Filter ? 1 : 0);
    }
    InstructionEmission &Added = add(semir::Opcode::LandingPad, Type, Operands);
    Added.Extra0 = Cleanup ? 1 : 0;
    Added.Indices.append(ClauseKinds.begin(), ClauseKinds.end());
    return true;
  }
  if (OpcodeName == "icmp" || OpcodeName == "fcmp") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    uint16_t InlineFlags = 0;
    if (OpcodeName == "fcmp" && parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    TokenIndex PredicateToken = Cursor.getIndex();
    llvm::StringRef PredicateName = Cursor.spelling();
    Cursor.advance();
    semir::TypeId OperandType = parseInstructionType();
    semir::ValueId Lhs = parseInstructionValue(OperandType);
    Cursor.consume(TokenKind::Comma);
    semir::ValueId Rhs = parseInstructionValue(OperandType);
    semir::TypeId ResultType = Context.Module.Types.addInteger(1);
    auto Predicate = getPredicate(PredicateName, OpcodeName == "fcmp");
    if (!Predicate) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, PredicateToken,
          {(OpcodeName + " predicate '" + PredicateName + "'").str()});
      return true;
    }
    InstructionEmission &Inst =
        add(OpcodeName == "icmp" ? semir::Opcode::ICmp : semir::Opcode::FCmp,
            ResultType, {Lhs, Rhs}, Flags);
    Inst.Predicate = static_cast<uint16_t>(*Predicate);
    return true;
  }

  return false;
}

} // namespace pllvm::detail
