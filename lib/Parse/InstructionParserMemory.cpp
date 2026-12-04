// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include <optional>
#include <string>
#include <utility>

namespace pllvm::detail {
bool InstructionParserImpl::parseMemory() {
  if (OpcodeName == "alloca") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    TokenIndex AllocatedTypeLocation = Cursor.getIndex();
    semir::TypeId AllocatedType = parseInstructionType();
    if (!isSizedType(AllocatedType)) {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               AllocatedTypeLocation,
                               {"alloca requires a sized type"});
      return true;
    }
    llvm::SmallVector<semir::ValueId, 4> Operands;
    uint32_t ExtraAlignment = 0;
    bool HasAlignment = false;
    unsigned AddressSpace = 0;
    bool FirstOperand = true;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        parseAlignment(ExtraAlignment, HasAlignment);
      } else if (Cursor.atKeyword("addrspace")) {
        Cursor.advance();
        expect(Cursor, TokenKind::LParen, "(");
        if (Cursor.at(TokenKind::Integer)) {
          uint64_t Value = 0;
          Cursor.spelling().getAsInteger(10, Value);
          AddressSpace = static_cast<unsigned>(Value);
        }
        Cursor.advance();
        expect(Cursor, TokenKind::RParen, ")");
      } else if (FirstOperand) {
        auto Typed = parseInstructionTypedValue();
        Operands.push_back(Typed.second);
        FirstOperand = false;
      } else {
        break;
      }
    }
    semir::TypeId Pointer = Context.Module.Types.addPointer(AddressSpace);
    InstructionEmission &Inst =
        add(semir::Opcode::Alloca, Pointer, Operands, Flags);
    Inst.Extra0 = AllocatedType.getRawEncoding();
    Inst.Alignment = ExtraAlignment;
    Inst.HasAlignment = HasAlignment;
    return true;
  }
  if (OpcodeName == "fence") {
    uint32_t Scope = parseSyncScope();
    uint16_t Ordering = parseOrdering();
    InstructionEmission &Added =
        add(semir::Opcode::Fence, Context.Module.VoidType, {});
    Added.Predicate = Ordering;
    Added.Extra1 = Scope;
    return true;
  }
  if (OpcodeName == "atomicrmw") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    uint32_t Operation = 0;
    if (std::optional<uint32_t> ParsedOperation =
            atomicOperation(Cursor.spelling())) {
      Operation = *ParsedOperation;
    } else {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               Cursor.getIndex(),
                               {"expected a binary operation in atomicrmw"});
      return true;
    }
    Cursor.advance();
    semir::TypeId PointerType = parseInstructionType();
    semir::ValueId Pointer = parseInstructionValue(PointerType);
    Cursor.consume(TokenKind::Comma);
    auto Value = parseInstructionTypedValue();
    uint32_t Scope = parseSyncScope();
    uint16_t Ordering = parseOrdering();
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        parseAlignment(Alignment, HasAlignment);
      }
    }
    InstructionEmission &Added = add(semir::Opcode::AtomicRMW, Value.first,
                                     {Pointer, Value.second}, Flags);
    Added.Extra0 = Operation;
    Added.Predicate = Ordering;
    Added.Extra1 = Scope;
    Added.Alignment = Alignment;
    Added.HasAlignment = HasAlignment;
    return true;
  }
  if (OpcodeName == "cmpxchg") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    bool Weak = false;
    if (Cursor.atKeyword("weak")) {
      Weak = true;
      Cursor.advance();
    }
    uint16_t ExtraFlags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(ExtraFlags);
    Flags |= ExtraFlags;
    semir::TypeId PointerType = parseInstructionType();
    semir::ValueId Pointer = parseInstructionValue(PointerType);
    Cursor.consume(TokenKind::Comma);
    auto Compare = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Replacement = parseInstructionTypedValue();
    uint32_t Scope = parseSyncScope();
    uint16_t Success = parseOrdering();
    uint16_t Failure = Success;
    if (Cursor.at(TokenKind::Identifier))
      Failure = parseOrdering();
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    if (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        parseAlignment(Alignment, HasAlignment);
      }
    }
    semir::TypeId ResultType = Context.Module.Types.addStruct(
        {Compare.first, Context.Module.Types.addInteger(1)}, false,
        semir::NameId());
    InstructionEmission &Added =
        add(semir::Opcode::CmpXchg, ResultType,
            {Pointer, Compare.second, Replacement.second}, Flags);
    Added.Predicate = Success;
    Added.Extra0 = Failure;
    Added.Extra1 = Weak ? 1 : 0;
    Added.Extra2 = Scope;
    Added.Alignment = Alignment;
    Added.HasAlignment = HasAlignment;
    return true;
  }

  if (OpcodeName == "load") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    semir::TypeId ResultType = parseInstructionType();
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = parseInstructionType();
    semir::ValueId Pointer = parseInstructionValue(PointerType);
    uint32_t Scope = semir::NameId::Invalid;
    uint16_t Ordering = 7;
    if (Flags & FlagAtomic) {
      Scope = parseSyncScope();
      Ordering = parseOrdering();
    }
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        parseAlignment(Alignment, HasAlignment);
      } else if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
      } else {
        break;
      }
    }
    InstructionEmission &Inst =
        add(semir::Opcode::Load, ResultType, {Pointer}, Flags);
    Inst.Alignment = Alignment;
    Inst.HasAlignment = HasAlignment;
    Inst.Predicate = Ordering;
    Inst.Extra1 = Scope;
    return true;
  }
  if (OpcodeName == "store") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    auto Typed = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = parseInstructionType();
    semir::ValueId Pointer = parseInstructionValue(PointerType);
    uint32_t Scope = semir::NameId::Invalid;
    uint16_t Ordering = 7;
    if (Flags & FlagAtomic) {
      Scope = parseSyncScope();
      Ordering = parseOrdering();
    }
    uint32_t Alignment = 0;
    bool HasAlignment = false;
    while (Cursor.consume(TokenKind::Comma)) {
      if (Cursor.atKeyword("align")) {
        Cursor.advance();
        parseAlignment(Alignment, HasAlignment);
      } else if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
      } else {
        break;
      }
    }
    InstructionEmission &Inst =
        add(semir::Opcode::Store, Context.Module.VoidType,
            {Typed.second, Pointer}, Flags);
    Inst.Alignment = Alignment;
    Inst.HasAlignment = HasAlignment;
    Inst.Predicate = Ordering;
    Inst.Extra1 = Scope;
    return true;
  }
  if (OpcodeName == "getelementptr") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    semir::TypeId SourceType = parseInstructionType();
    Cursor.consume(TokenKind::Comma);
    semir::TypeId PointerType = parseInstructionType();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    Operands.push_back(parseInstructionValue(PointerType));
    semir::TypeId CurrentType = SourceType;
    bool FirstIndex = true;
    while (Cursor.consume(TokenKind::Comma)) {
      TokenIndex FieldLocation = Cursor.getIndex();
      std::string FieldText;
      if (parseFieldName(FieldText)) {
        if (FirstIndex) {
          Context.Host.reportError(
              DiagnosticID::err_invalid_gep, FieldLocation,
              {"a field designator requires a preceding struct index"});
          FirstIndex = false;
          continue;
        }
        std::optional<unsigned> Field =
            resolveField(CurrentType, FieldText, FieldLocation);
        if (Field) {
          Operands.push_back(
              makeIndexValue(Context.Module.Types.addInteger(32), *Field));
          PendingRanges.push_back({FieldLocation, Cursor.previousIndex()});
          CurrentType = indexedType(CurrentType, *Field);
        }
        FirstIndex = false;
        continue;
      }
      semir::TypeId IndexType = parseInstructionType();
      if (Cursor.at(TokenKind::Dot)) {
        FieldLocation = Cursor.getIndex();
        if (parseFieldName(FieldText)) {
          if (FirstIndex) {
            Context.Host.reportError(
                DiagnosticID::err_invalid_gep, FieldLocation,
                {"a field designator requires a preceding struct index"});
          } else {
            std::optional<unsigned> Field =
                resolveField(CurrentType, FieldText, FieldLocation);
            if (Field) {
              Operands.push_back(makeIndexValue(IndexType, *Field));
              PendingRanges.push_back({FieldLocation, Cursor.previousIndex()});
              CurrentType = indexedType(CurrentType, *Field);
            }
          }
          FirstIndex = false;
          continue;
        }
      }
      semir::ValueId IndexValue = parseInstructionValue(IndexType);
      Operands.push_back(IndexValue);
      if (!FirstIndex) {
        const semir::Value &IndexRecord = Context.Module.Values.get(IndexValue);
        if (IndexRecord.Kind == semir::ValueKind::Constant) {
          const semir::Constant &Constant =
              Context.Module.Constants.get(semir::ConstantId(IndexRecord.Data));
          if (Constant.Kind == semir::ConstantKind::Integer) {
            CurrentType =
                indexedType(CurrentType,
                            Context.Module.Constants
                                .getInteger(semir::ConstantId(IndexRecord.Data))
                                .getZExtValue());
          } else {
            CurrentType = semir::TypeId();
          }
        } else {
          CurrentType = semir::TypeId();
        }
      }
      FirstIndex = false;
    }
    semir::TypeId ResultType = Context.Module.Types.addPointer(0);
    InstructionEmission &Inst =
        add(semir::Opcode::GetElementPtr, ResultType, Operands, Flags);
    Inst.Extra0 = SourceType.getRawEncoding();
    return true;
  }

  if (OpcodeName == "phi") {
    uint16_t InlineFlags = 0;
    if (parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    semir::TypeId Type = parseInstructionType();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    while (Cursor.consume(TokenKind::LBracket)) {
      semir::ValueId Incoming = parseInstructionValue(Type);
      Cursor.consume(TokenKind::Comma);
      semir::ValueId BlockValue =
          parseInstructionValue(Context.Module.LabelType);
      expect(Cursor, TokenKind::RBracket, "]");
      Operands.push_back(Incoming);
      Operands.push_back(BlockValue);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    add(semir::Opcode::Phi, Type, Operands);
    return true;
  }
  if (OpcodeName == "select") {
    uint16_t InlineFlags = 0;
    if (parseFastMath(Cursor, InlineFlags)) {
      FastMath |= InlineFlags;
      HasFastMath = true;
    }
    semir::TypeId ConditionType = parseInstructionType();
    semir::ValueId Condition = parseInstructionValue(ConditionType);
    Cursor.consume(TokenKind::Comma);
    auto TrueValue = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto FalseValue = parseInstructionTypedValue();
    add(semir::Opcode::Select, TrueValue.first,
        {Condition, TrueValue.second, FalseValue.second});
    return true;
  }

  return false;
}

} // namespace pllvm::detail
