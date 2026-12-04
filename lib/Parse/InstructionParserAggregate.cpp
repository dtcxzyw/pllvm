// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include <string>

namespace pllvm::detail {
bool InstructionParserImpl::parseAggregate() {
  if (OpcodeName == "bitextract") {
    semir::TypeId ResultType = parseInstructionType();
    Cursor.consume(TokenKind::Comma);
    auto Source = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Offset = parseInstructionTypedValue();
    add(semir::Opcode::BitExtract, ResultType, {Source.second, Offset.second});
    return true;
  }
  if (OpcodeName == "bitinsert") {
    auto Base = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Value = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Offset = parseInstructionTypedValue();
    add(semir::Opcode::BitInsert, Base.first,
        {Base.second, Value.second, Offset.second});
    return true;
  }
  if (OpcodeName == "extractelement") {
    auto Vector = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Index = parseInstructionTypedValue();
    const semir::Type &VectorType = Context.Module.Types.get(Vector.first);
    semir::TypeId Element(VectorType.Data0);
    add(semir::Opcode::ExtractElement, Element, {Vector.second, Index.second});
    return true;
  }
  if (OpcodeName == "insertelement") {
    auto Vector = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Value = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Index = parseInstructionTypedValue();
    add(semir::Opcode::InsertElement, Vector.first,
        {Vector.second, Value.second, Index.second});
    return true;
  }
  if (OpcodeName == "shufflevector") {
    auto First = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Second = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Mask = parseInstructionTypedValue();
    const semir::Type &MaskType = Context.Module.Types.get(Mask.first);
    semir::TypeId Element(Context.Module.Types.get(First.first).Data0);
    semir::TypeId Result =
        Context.Module.Types.addVector(Element, MaskType.Data1, false);
    add(semir::Opcode::ShuffleVector, Result,
        {First.second, Second.second, Mask.second});
    return true;
  }
  if (OpcodeName == "extractvalue") {
    auto Aggregate = parseInstructionTypedValue();
    llvm::SmallVector<semir::ValueId, 4> Operands = {Aggregate.second};
    llvm::SmallVector<unsigned, 4> Indices;
    semir::TypeId CurrentType = Aggregate.first;
    parseAggregateIndices(CurrentType, Indices);
    InstructionEmission &Inst =
        add(semir::Opcode::ExtractValue, CurrentType, Operands);
    Inst.Indices.append(Indices.begin(), Indices.end());
    Inst.Extra0 = Indices.empty() ? 0 : Indices[0];
    return true;
  }
  if (OpcodeName == "insertvalue") {
    auto Aggregate = parseInstructionTypedValue();
    Cursor.consume(TokenKind::Comma);
    auto Element = parseInstructionTypedValue();
    llvm::SmallVector<semir::ValueId, 4> Operands = {Aggregate.second,
                                                     Element.second};
    llvm::SmallVector<unsigned, 4> Indices;
    semir::TypeId CurrentType = Aggregate.first;
    parseAggregateIndices(CurrentType, Indices);
    InstructionEmission &Inst =
        add(semir::Opcode::InsertValue, Aggregate.first, Operands);
    Inst.Indices.append(Indices.begin(), Indices.end());
    Inst.Extra0 = Indices.empty() ? 0 : Indices[0];
    return true;
  }

  if (OpcodeName == "freeze") {
    auto Operand = parseInstructionTypedValue();
    add(semir::Opcode::Freeze, Operand.first, {Operand.second});
    return true;
  }

  return false;
}

} // namespace pllvm::detail
