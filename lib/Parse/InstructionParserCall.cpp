// SPDX-License-Identifier: Apache-2.0
#include "InstructionParserInternal.h"

#include "pllvm/Syntax/Attributes.h"

#include "llvm/ADT/StringSwitch.h"

#include <string>
#include <utility>

namespace pllvm::detail {
bool InstructionParserImpl::parseCall() {
  if (OpcodeName == "call" || OpcodeName == "invoke" ||
      OpcodeName == "callbr") {
    if (TailCallKind != 0 && OpcodeName != "call") {
      Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                               OpcodeToken,
                               {"tail call kind is only valid on 'call'"});
      TailCallKind = 0;
    }
    uint16_t InlineFastMath = 0;
    if (parseFastMath(Cursor, InlineFastMath)) {
      FastMath |= InlineFastMath;
      HasFastMath = true;
    }
    uint16_t CallingConv = 0;
    while (!Cursor.atEnd()) {
      llvm::StringRef Convention = Cursor.spelling();
      if (Convention == "cc") {
        Cursor.advance();
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        CallingConv = static_cast<uint16_t>(Value);
        Cursor.advance();
        continue;
      }
      auto Named = parseCallingConvName(Convention);
      if (Named) {
        CallingConv = *Named;
        Cursor.advance();
        continue;
      }
      // Anything else is either a return attribute or the start of the return
      // type. An identifier in neither position is a misspelled convention;
      // report it instead of treating it as a string attribute.
      if (Cursor.at(TokenKind::Identifier) &&
          !isKnownAttributeName(Convention) && !isTypeKeyword() &&
          !isValueKeyword(Convention) && !Cursor.atKeyword("addrspace")) {
        Context.Host.reportError(
            DiagnosticID::err_invalid_instruction, Cursor.getIndex(),
            {("unknown calling convention '" + Convention + "'").str()});
        Cursor.advance();
      }
      break;
    }
    llvm::SmallVector<semir::AttributeId, 4> ReturnAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
        ReturnAttributeRanges;
    parseCallAttributes(ReturnAttributes, &ReturnAttributeRanges);
    uint32_t CallAddressSpace = ~0u;
    TokenIndex AddressSpaceIndex = Cursor.getIndex();
    if (Cursor.atKeyword("addrspace")) {
      Cursor.advance();
      expect(Cursor, TokenKind::LParen, "(");
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t Value = 0;
        Cursor.spelling().getAsInteger(10, Value);
        CallAddressSpace = static_cast<uint32_t>(Value);
        Cursor.advance();
      }
      expect(Cursor, TokenKind::RParen, ")");
      if (OpcodeName == "callbr") {
        Context.Host.reportError(
            DiagnosticID::err_unsupported_construct, AddressSpaceIndex,
            {"addrspace on callbr (LLVM 24 does not support it)"});
        CallAddressSpace = ~0u;
      }
    }
    semir::TypeId ReturnType = parseInstructionType();
    llvm::SmallVector<semir::ValueId, 4> Operands;
    llvm::SmallVector<semir::TypeId, 4> ArgumentTypes;
    llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 4>, 2>
        ArgumentAttributes;
    llvm::SmallVector<llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>,
                      0>
        ArgumentAttributeRanges;
    llvm::SmallVector<semir::TypeId, 4> ExplicitParamTypes;
    bool ExplicitVarArg = false;
    bool HasExplicitType = false;
    if (Context.Module.Types.get(ReturnType).Kind ==
        semir::TypeKind::Function) {
      const semir::Type &FunctionType = Context.Module.Types.get(ReturnType);
      HasExplicitType = true;
      ReturnType = semir::TypeId(FunctionType.Data0);
      if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName) ||
          Cursor.atKeyword("asm")) {
        ExplicitVarArg = (FunctionType.Flags & 1) != 0;
        ExplicitParamTypes.append(
            Context.Module.Types
                .getTypeList(FunctionType.Data1, FunctionType.Data2)
                .begin(),
            Context.Module.Types
                .getTypeList(FunctionType.Data1, FunctionType.Data2)
                .end());
      } else {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          if (Cursor.at(TokenKind::Ellipsis)) {
            ExplicitVarArg = true;
            Cursor.advance();
            continue;
          }
          ExplicitParamTypes.push_back(parseInstructionType());
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RParen);
      }
    }
    auto IsFloatingPointType = [&](semir::TypeId Type) {
      const semir::Type &Record = Context.Module.Types.get(Type);
      if (Record.Kind == semir::TypeKind::Float)
        return true;
      if (Record.Kind != semir::TypeKind::Vector)
        return false;
      return Context.Module.Types.get(semir::TypeId(Record.Data0)).Kind ==
             semir::TypeKind::Float;
    };
    if (HasFastMath && !IsFloatingPointType(ReturnType)) {
      Context.Host.reportError(
          DiagnosticID::err_invalid_instruction, OpcodeToken,
          {"fast-math flags require a floating-point return type"});
      FastMath = 0;
      HasFastMath = false;
    }
    if (!HasExplicitType && Cursor.consume(TokenKind::LParen)) {
      HasExplicitType = true;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        if (Cursor.at(TokenKind::Ellipsis)) {
          ExplicitVarArg = true;
          Cursor.advance();
          continue;
        }
        ExplicitParamTypes.push_back(parseInstructionType());
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      expect(Cursor, TokenKind::RParen, ")");
    }
    semir::TypeId CalleeType;
    semir::FunctionId DirectCallee;
    bool ArgumentsParsed = false;
    bool IndirectCallee = false;
    if (Cursor.atKeyword("asm")) {
      TokenIndex AsmLocation = Cursor.getIndex();
      PendingRanges.push_back({AsmLocation, AsmLocation});
      Cursor.advance();
      unsigned AsmFlags = 0;
      while (!Cursor.atEnd()) {
        if (Cursor.atKeyword("sideeffect")) {
          AsmFlags |= 1;
          Cursor.advance();
        } else if (Cursor.atKeyword("alignstack")) {
          AsmFlags |= 2;
          Cursor.advance();
        } else if (Cursor.atKeyword("inteldialect")) {
          AsmFlags |= 4;
          Cursor.advance();
        } else if (Cursor.atKeyword("unwind")) {
          AsmFlags |= 8;
          Cursor.advance();
        } else {
          break;
        }
      }
      std::string AsmString = parseString(Cursor);
      Cursor.consume(TokenKind::Comma);
      std::string Constraints = parseString(Cursor);
      llvm::SmallVector<semir::TypeId, 4> ArgumentTypes;
      if (Cursor.consume(TokenKind::LParen)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
          semir::TypeId ArgumentType = parseInstructionType();
          llvm::SmallVector<semir::AttributeId, 4> Attributes;
          llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
              AttributeRanges;
          parseCallAttributes(Attributes, &AttributeRanges);
          semir::ValueId ArgumentValue = parseInstructionValue(ArgumentType);
          ArgumentTypes.push_back(ArgumentType);
          Operands.push_back(ArgumentValue);
          ArgumentAttributes.push_back(std::move(Attributes));
          ArgumentAttributeRanges.push_back(std::move(AttributeRanges));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        expect(Cursor, TokenKind::RParen, ")");
      }
      CalleeType =
          Context.Module.Types.addFunction(ReturnType, ArgumentTypes, false);
      Context.Host.validateInlineAsm(CalleeType, Constraints, AsmLocation);
      Operands.insert(
          Operands.begin(),
          makeConstantValue(Context.Module, CalleeType,
                            Context.Module.Constants.addInlineAsm(
                                CalleeType, AsmString, Constraints, AsmFlags)));
      ArgumentsParsed = true;
    } else if (Cursor.at(TokenKind::GlobalName) ||
               Cursor.at(TokenKind::LocalName)) {
      TokenIndex CalleeIndex = Cursor.getIndex();
      bool CalleeIsLocal = Cursor.at(TokenKind::LocalName);
      std::string CalleeName = stripSigil(Cursor.spelling()).str();
      TokenIndex CalleeNameIndex = Cursor.getIndex();
      Context.Host.validateIntrinsicTarget(
          CalleeName, Context.Host.functionTargetCPU(),
          Context.Host.functionTargetFeatures(), CalleeNameIndex);
      PendingRanges.insert(PendingRanges.begin(),
                           {CalleeNameIndex, CalleeNameIndex});
      Cursor.advance();
      llvm::SmallVector<semir::TypeId, 4> TemplateTypeArgs;
      llvm::SmallVector<semir::ConstantId, 4> TemplateValueArgs;
      bool IsTemplateCall = false;
      if (Cursor.at(TokenKind::Less) && Context.Host.hasTemplate(CalleeName)) {
        IsTemplateCall = true;
        Cursor.advance();
        size_t ParamIndex = 0;
        while (
            Context.Host.templateParamIsType(CalleeName, ParamIndex) ||
            Context.Host.templateParamType(CalleeName, ParamIndex).isValid()) {
          if (Context.Host.templateParamIsType(CalleeName, ParamIndex)) {
            TemplateTypeArgs.push_back(parseInstructionType());
          } else {
            semir::TypeId ValueType =
                Context.Host.templateParamType(CalleeName, ParamIndex);
            if (!ValueType.isValid())
              ValueType = Context.Module.Types.addInteger(64);
            if (Context.Module.Types.get(ValueType).Kind ==
                semir::TypeKind::Integer) {
              TokenIndex Begin = Cursor.getIndex();
              TokenIndex Next;
              semir::ConstantId Constant =
                  Context.Host.parseTemplateIntExpression(
                      ValueType, Cursor.getIndex(), Cursor.getEnd(), Next);
              Cursor.advanceTo(Next);
              PendingRanges.push_back({Begin, Cursor.previousIndex()});
              TemplateValueArgs.push_back(Constant);
            } else {
              TemplateValueArgs.push_back(parseInstructionConstant(ValueType));
            }
          }
          ++ParamIndex;
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        if (!Cursor.at(TokenKind::Greater)) {
          Context.Host.reportError(DiagnosticID::err_template_too_many_args,
                                   CalleeNameIndex, {CalleeName});
          unsigned Depth = 0;
          while (!Cursor.atEnd()) {
            if (Cursor.at(TokenKind::Less))
              ++Depth;
            else if (Cursor.at(TokenKind::Greater)) {
              if (Depth == 0) {
                Cursor.advance();
                break;
              }
              --Depth;
            }
            Cursor.advance();
          }
        } else {
          Cursor.advance();
        }
      } else if (Cursor.at(TokenKind::Less)) {
        Context.Host.reportError(DiagnosticID::err_template_not_template,
                                 CalleeNameIndex, {CalleeName});
        unsigned Depth = 0;
        do {
          if (Cursor.at(TokenKind::Less))
            ++Depth;
          else if (Cursor.at(TokenKind::Greater))
            --Depth;
          Cursor.advance();
        } while (!Cursor.atEnd() && Depth != 0);
      }
      if (CalleeIsLocal) {
        semir::ValueId Value =
            Context.Host.lookupValue(CalleeName, CalleeIndex, ReturnType);
        Operands.push_back(Value);
        CalleeType = Context.Module.Values.get(Value).Type;
        IndirectCallee = true;
      } else if (Cursor.at(TokenKind::LParen)) {
        semir::FunctionId ResolvedFunction;
        if (IsTemplateCall) {
          ResolvedFunction = Context.Host.instantiateTemplate(
              CalleeName, TemplateTypeArgs, TemplateValueArgs, CalleeNameIndex);
        }
        semir::FunctionId Fit = IsTemplateCall
                                    ? semir::FunctionId()
                                    : Context.Host.findFunction(CalleeName);
        if (IsTemplateCall) {
          if (ResolvedFunction.isValid()) {
            DirectCallee = ResolvedFunction;
            semir::Function &Callee =
                Context.Module.Functions[ResolvedFunction.getRawEncoding()];
            CalleeType = Callee.Type;
            Operands.push_back(
                makeConstantValue(Context.Module, Callee.Type,
                                  Context.Module.Constants.addFunction(
                                      Callee.Type, ResolvedFunction)));
          } else {
            CalleeType = Context.Module.Types.addFunction(ReturnType, {}, true);
            Operands.push_back(
                makeConstantValue(Context.Module, CalleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, CalleeType)));
          }
        } else if (!Fit.isValid()) {
          semir::FunctionId Deferred =
              Context.Host.findOrCreateDeferredFunction(CalleeName, ReturnType,
                                                        CalleeIndex);
          if (Deferred.isValid()) {
            DirectCallee = Deferred;
            semir::Function &Callee =
                Context.Module.Functions[Deferred.getRawEncoding()];
            CalleeType = Callee.Type;
            Operands.push_back(makeConstantValue(
                Context.Module, Callee.Type,
                Context.Module.Constants.addFunction(Callee.Type, Deferred)));
          } else {
            Context.Host.reportError(DiagnosticID::err_unknown_symbol,
                                     CalleeIndex, {CalleeName});
            CalleeType = Context.Module.Types.addFunction(ReturnType, {}, true);
            Operands.push_back(
                makeConstantValue(Context.Module, CalleeType,
                                  Context.Module.Constants.addSimple(
                                      semir::ConstantKind::Undef, CalleeType)));
          }
        } else {
          DirectCallee = Fit;
          semir::Function &Callee =
              Context.Module.Functions[Fit.getRawEncoding()];
          CalleeType = Callee.Type;
          Operands.push_back(makeConstantValue(
              Context.Module, CalleeType,
              Context.Module.Constants.addFunction(Callee.Type, Fit)));
        }
      } else {
        semir::ValueId Value =
            Context.Host.lookupValue(CalleeName, CalleeIndex, ReturnType);
        Operands.push_back(Value);
        CalleeType = Context.Module.Values.get(Value).Type;
        IndirectCallee = true;
      }
    } else {
      Context.Host.reportError(DiagnosticID::err_expected_global,
                               Cursor.getIndex(), {});
      return true;
    }
    if (!ArgumentsParsed && Cursor.consume(TokenKind::LParen)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        semir::TypeId ArgumentType = parseInstructionType();
        llvm::SmallVector<semir::AttributeId, 4> Attributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> AttributeRanges;
        parseCallAttributes(Attributes, &AttributeRanges);
        ArgumentTypes.push_back(ArgumentType);
        Operands.push_back(parseInstructionValue(ArgumentType));
        ArgumentAttributes.push_back(std::move(Attributes));
        ArgumentAttributeRanges.push_back(std::move(AttributeRanges));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      expect(Cursor, TokenKind::RParen, ")");
    }
    // Store the call-site function type written in the instruction.  LLVM
    // permits a call whose written signature differs from the callee's
    // declaration, treating the callee as a pointer with that signature.
    // Variadic declarations are the exception: the callee's `...` is part of
    // the call type, so keep the declaration signature when no explicit type
    // was written.
    bool UseDeclaredSignature = false;
    if (DirectCallee.isValid() && !IndirectCallee && !HasExplicitType) {
      const semir::Function &Callee =
          Context.Module.Functions[DirectCallee.getRawEncoding()];
      const semir::Type &Signature = Context.Module.Types.get(Callee.Type);
      UseDeclaredSignature = !Callee.IsPlaceholder &&
                             Signature.Kind == semir::TypeKind::Function &&
                             (Signature.Flags & 1) != 0;
    }
    if (!UseDeclaredSignature && (IndirectCallee || DirectCallee.isValid())) {
      llvm::SmallVector<semir::TypeId, 4> ParameterTypes;
      if (HasExplicitType) {
        ParameterTypes.append(ExplicitParamTypes.begin(),
                              ExplicitParamTypes.end());
      } else {
        // Do not derive parameter types from the operand values: a global
        // object operand has pointer type in LLVM IR even when its definition
        // is an array or struct.
        ParameterTypes.append(ArgumentTypes.begin(), ArgumentTypes.end());
      }
      CalleeType = Context.Module.Types.addFunction(ReturnType, ParameterTypes,
                                                    ExplicitVarArg);
    }
    uint32_t ArgumentCount = static_cast<uint32_t>(Operands.size() - 1);
    // invoke and callbr place call-site attributes before the destination
    // labels; call allows attributes after operand bundles and handles them
    // below.
    llvm::SmallVector<semir::AttributeId, 4> EarlyCallAttributes;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
        EarlyCallAttributeRanges;
    if (OpcodeName != "call")
      parseCallAttributes(EarlyCallAttributes, &EarlyCallAttributeRanges);
    llvm::SmallVector<
        std::pair<semir::NameId, llvm::SmallVector<semir::ValueId, 4>>, 0>
        Bundles;
    llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> BundleRanges;
    while (Cursor.consume(TokenKind::LBracket)) {
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (!Cursor.at(TokenKind::String))
          break;
        TokenIndex BundleStart = Cursor.getIndex();
        std::string Tag = parseString(Cursor);
        llvm::SmallVector<semir::ValueId, 4> Inputs;
        if (Cursor.consume(TokenKind::LParen)) {
          while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
            Inputs.push_back(parseInstructionTypedValue().second);
            if (!Cursor.consume(TokenKind::Comma))
              break;
          }
          expect(Cursor, TokenKind::RParen, ")");
        }
        Bundles.push_back({Context.Module.Names.add(Tag), std::move(Inputs)});
        BundleRanges.push_back({BundleStart, Cursor.previousIndex()});
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    InstructionEmission *Inst = nullptr;
    if (OpcodeName == "call") {
      Inst = &add(semir::Opcode::Call, ReturnType, Operands);
    } else if (OpcodeName == "invoke") {
      Cursor.consumeKeyword("to");
      Cursor.consumeKeyword("label");
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
      Cursor.consumeKeyword("unwind");
      Cursor.consumeKeyword("label");
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
      Inst = &add(semir::Opcode::Invoke, ReturnType, Operands);
    } else {
      Cursor.consumeKeyword("to");
      if (Cursor.atKeyword("label"))
        Cursor.advance();
      Operands.push_back(parseInstructionValue(Context.Module.LabelType));
      if (Cursor.consume(TokenKind::LBracket)) {
        while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
          if (Cursor.atKeyword("label"))
            Cursor.advance();
          Operands.push_back(parseInstructionValue(Context.Module.LabelType));
          if (!Cursor.consume(TokenKind::Comma))
            break;
        }
        Cursor.consume(TokenKind::RBracket);
      }
      Inst = &add(semir::Opcode::CallBr, ReturnType, Operands);
    }
    if (Inst) {
      Inst->ReturnAttributes = ReturnAttributes;
      Inst->ReturnAttributeRanges = std::move(ReturnAttributeRanges);
      Inst->ArgumentAttributes = std::move(ArgumentAttributes);
      Inst->ArgumentAttributeRanges = std::move(ArgumentAttributeRanges);
      for (semir::AttributeId Attribute : EarlyCallAttributes)
        Inst->Attributes.push_back(Attribute);
      Inst->AttributeRanges.append(EarlyCallAttributeRanges.begin(),
                                   EarlyCallAttributeRanges.end());
    }
    for (auto &Bundle : Bundles)
      Inst->Bundles.push_back({Bundle.first, std::move(Bundle.second)});
    Inst->BundleRanges = std::move(BundleRanges);
    Inst->Extra0 = CalleeType.getRawEncoding();
    Inst->Extra1 = ArgumentCount;
    Inst->CallingConv = CallingConv;
    Inst->TailCallKind = TailCallKind;
    Inst->CallAddressSpace = CallAddressSpace;
    // Call-site attributes.
    while (!Cursor.atEnd()) {
      if (Cursor.at(TokenKind::Hash) || Cursor.at(TokenKind::AttrGroup) ||
          Cursor.at(TokenKind::String) ||
          (Cursor.at(TokenKind::Identifier) &&
           isKnownAttributeName(Cursor.spelling()))) {
        llvm::SmallVector<semir::AttributeId, 4> CallAttributes;
        llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4>
            CallAttributeRanges;
        parseCallAttributes(CallAttributes, &CallAttributeRanges);
        for (semir::AttributeId Attribute : CallAttributes)
          Inst->Attributes.push_back(Attribute);
        Inst->AttributeRanges.append(CallAttributeRanges.begin(),
                                     CallAttributeRanges.end());
        break;
      }
      if (Cursor.atKeyword("!dbg")) {
        Cursor.advance(2);
        continue;
      }
      Cursor.advance();
    }
    return true;
  }

  return false;
}

} // namespace pllvm::detail
