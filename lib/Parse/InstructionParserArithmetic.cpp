// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include "llvm/ADT/StringMap.h"

#include <string>

using namespace llvm;

namespace pllvm::detail {
bool InstructionParserImpl::parseArithmetic() {
  static const StringMap<semir::Opcode> BinaryOps = {
      {"add", semir::Opcode::Add},   {"fadd", semir::Opcode::FAdd},
      {"sub", semir::Opcode::Sub},   {"fsub", semir::Opcode::FSub},
      {"mul", semir::Opcode::Mul},   {"fmul", semir::Opcode::FMul},
      {"udiv", semir::Opcode::UDiv}, {"sdiv", semir::Opcode::SDiv},
      {"fdiv", semir::Opcode::FDiv}, {"urem", semir::Opcode::URem},
      {"srem", semir::Opcode::SRem}, {"frem", semir::Opcode::FRem},
      {"shl", semir::Opcode::Shl},   {"lshr", semir::Opcode::LShr},
      {"ashr", semir::Opcode::AShr}, {"and", semir::Opcode::And},
      {"or", semir::Opcode::Or},     {"xor", semir::Opcode::Xor},
  };
  auto BinaryIt = BinaryOps.find(OpcodeName);
  if (BinaryIt != BinaryOps.end()) {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    semir::TypeId Type = parseInstructionType();
    semir::ValueId Lhs = parseInstructionValue(Type);
    Cursor.consume(TokenKind::Comma);
    semir::ValueId Rhs = parseInstructionValue(Type);
    add(BinaryIt->second, Type, {Lhs, Rhs}, Flags);
    return true;
  }
  if (OpcodeName == "fneg") {
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    semir::TypeId Type = parseInstructionType();
    semir::ValueId Operand = parseInstructionValue(Type);
    add(semir::Opcode::FNeg, Type, {Operand}, Flags);
    return true;
  }

  static const StringMap<semir::Opcode> CastOps = {
      {"trunc", semir::Opcode::Trunc},
      {"zext", semir::Opcode::ZExt},
      {"sext", semir::Opcode::SExt},
      {"fptrunc", semir::Opcode::FPTrunc},
      {"fpext", semir::Opcode::FPExt},
      {"fptoui", semir::Opcode::FPToUI},
      {"fptosi", semir::Opcode::FPToSI},
      {"uitofp", semir::Opcode::UIToFP},
      {"sitofp", semir::Opcode::SIToFP},
      {"ptrtoint", semir::Opcode::PtrToInt},
      {"ptrtoaddr", semir::Opcode::PtrToAddr},
      {"inttoptr", semir::Opcode::IntToPtr},
      {"bitcast", semir::Opcode::BitCast},
      {"addrspacecast", semir::Opcode::AddrSpaceCast},
  };
  auto CastIt = CastOps.find(OpcodeName);
  if (CastIt != CastOps.end()) {
    // Conversions to floating point accept fast-math flags before their
    // instruction flags, as in `uitofp nsz nneg i32 %x to float`.
    uint16_t InlineFastMath = 0;
    if ((OpcodeName == "fptrunc" || OpcodeName == "fpext" ||
         OpcodeName == "uitofp" || OpcodeName == "sitofp") &&
        parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    uint16_t Flags = parseInstructionFlags(Cursor);
    reportInvalidInstructionFlags(Flags);
    semir::TypeId SourceType = parseInstructionType();
    semir::ValueId Operand = parseInstructionValue(SourceType);
    Cursor.consumeKeyword("to");
    TokenIndex TargetBegin = Cursor.getIndex();
    semir::TypeId TargetType = parseInstructionType();
    add(CastIt->second, TargetType, {Operand}, Flags, 0,
        {TargetBegin, Cursor.previousIndex()});
    return true;
  }

  return false;
}

} // namespace pllvm::detail
