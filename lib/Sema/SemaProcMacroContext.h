// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMA_SEMAPROCMACROCONTEXT_H
#define PLLVM_SEMA_SEMAPROCMACROCONTEXT_H

#include "SemaInternal.h"

namespace pllvm {

/// Shared state and argument helpers for procedural macro builder evaluation.
///
/// The builder dispatch is split over several translation units by domain.
/// Each domain receives this context instead of recreating the handle-to-IR
/// conversions and insertion-point bookkeeping.  The context deliberately
/// refers to the live Sema implementation: module tables and insertion-point
/// state stay owned by Sema, while the argument vector belongs to the current
/// builder call.
struct Sema::Impl::ProcMacroContext {
  ProcMacroContext(Impl &Sema, llvm::SmallVectorImpl<ProcValue> &Args,
                   TokenIndex Location)
      : Sema(Sema), Args(Args), Location(Location) {}

  bool isValidValue(const ProcValue &Value) const {
    switch (Value.ValueKind) {
    case ProcValue::Kind::Type:
      return Value.ID < Sema.Module.Types.size();
    case ProcValue::Kind::Function:
      return Value.ID < Sema.Module.Functions.size();
    case ProcValue::Kind::Global:
      return Value.ID < Sema.Module.Globals.size();
    case ProcValue::Kind::Block:
      return Value.ID < Sema.Module.Blocks.size();
    case ProcValue::Kind::Value:
      return Value.ID < Sema.Module.Values.size();
    case ProcValue::Kind::Attribute:
      return Value.ID < Sema.Module.Attributes.size();
    case ProcValue::Kind::Metadata:
      return Value.ID < Sema.Module.Metadata.size();
    case ProcValue::Kind::DebugMetadata:
      return Value.ID < Sema.Module.DebugMetadata.size();
    case ProcValue::Kind::Alias:
      return Value.ID < Sema.Module.Aliases.size();
    case ProcValue::Kind::Invalid:
      return false;
    default:
      return true;
    }
  }

  bool require(size_t Count) const { return Args.size() >= Count; }

  bool listElementsAre(size_t Index, ProcValue::Kind Kind) const {
    if (!requireKind(Index, ProcValue::Kind::List) ||
        Args[Index].ElementKinds.size() != Args[Index].Elements.size())
      return false;
    return llvm::all_of(
        Args[Index].ElementKinds,
        [Kind](ProcValue::Kind ElementKind) { return ElementKind == Kind; });
  }

  bool listIdsInRange(size_t Index, size_t Count) const {
    if (!requireKind(Index, ProcValue::Kind::List))
      return false;
    return llvm::all_of(Args[Index].Elements,
                        [Count](uint64_t Id) { return Id < Count; });
  }

  bool isValidValueId(semir::ValueId Value) const {
    return Value.isValid() &&
           Value.getRawEncoding() < Sema.Module.Values.size();
  }

  bool requireKind(size_t Index, ProcValue::Kind Kind) const {
    return Args.size() > Index && Args[Index].ValueKind == Kind &&
           isValidValue(Args[Index]);
  }

  llvm::StringRef symbolText(size_t Index) const {
    if (Args.size() <= Index ||
        (Args[Index].ValueKind != ProcValue::Kind::Symbol &&
         Args[Index].ValueKind != ProcValue::Kind::String))
      return llvm::StringRef();
    return Args[Index].Text;
  }

  semir::BlockId blockArg(size_t Index) const {
    if (!requireKind(Index, ProcValue::Kind::Block))
      return {};
    return semir::BlockId(static_cast<uint32_t>(Args[Index].ID));
  }

  semir::ValueId valueArg(size_t Index) const {
    if (Args.size() <= Index)
      return {};
    if (Args[Index].ValueKind == ProcValue::Kind::Block) {
      if (!isValidValue(Args[Index]))
        return {};
      return Sema.Module.Values.add(semir::ValueKind::BasicBlock,
                                    Sema.Module.LabelType,
                                    static_cast<uint32_t>(Args[Index].ID));
    }
    if (!requireKind(Index, ProcValue::Kind::Value))
      return {};
    return semir::ValueId(static_cast<uint32_t>(Args[Index].ID));
  }

  semir::BlockId insertionBlockArg(size_t Index) const {
    uint32_t Point = insertionPointArg(Index);
    if (Point >= Sema.InsertionPoints.size())
      return {};
    return Sema.InsertionPoints[Point].Block;
  }

  uint32_t makeInsertionPoint(semir::BlockId Block, size_t Index) {
    uint32_t Id = static_cast<uint32_t>(Sema.InsertionPoints.size());
    Sema.InsertionPoints.push_back({Block, Index});
    return Id;
  }

  bool isInsertPointArg(size_t Index) const {
    return Args.size() > Index &&
           Args[Index].ValueKind == ProcValue::Kind::InsertionPoint;
  }

  uint32_t insertionPointArg(size_t Index) const {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::InsertionPoint ||
        Args[Index].ID >= Sema.InsertionPoints.size())
      return ~0u;
    return static_cast<uint32_t>(Args[Index].ID);
  }

  semir::TypeId typeArg(size_t Index) const {
    if (!requireKind(Index, ProcValue::Kind::Type))
      return {};
    return semir::TypeId(static_cast<uint32_t>(Args[Index].ID));
  }

  uint16_t trailingFlags(size_t Index) const {
    if (Args.size() <= Index ||
        Args[Index].ValueKind != ProcValue::Kind::Integer)
      return 0;
    return static_cast<uint16_t>(Impl::procInt(Args[Index]));
  }

  semir::ValueId coerceValue(size_t Index, semir::TypeId Type) {
    if (Args[Index].ValueKind == ProcValue::Kind::Value)
      return valueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Block)
      return valueArg(Index);
    if (Args[Index].ValueKind == ProcValue::Kind::Integer) {
      unsigned Bits = 64;
      if (Type.isValid() &&
          Sema.Module.Types.get(Type).Kind == semir::TypeKind::Integer)
        Bits = Sema.Module.Types.get(Type).Data0;
      semir::ConstantId Constant = Sema.Module.Constants.addInteger(
          Type, Args[Index].Integer.sextOrTrunc(Bits));
      return Sema.Module.Values.add(semir::ValueKind::Constant, Type,
                                    Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Float) {
      semir::ConstantId Constant =
          Sema.Module.Constants.addFloat(Type, Args[Index].Float);
      return Sema.Module.Values.add(semir::ValueKind::Constant, Type,
                                    Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Global) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Sema.Module.Globals.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Sema.Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Sema.Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
      return Sema.Module.Values.add(semir::ValueKind::Constant, PointerType,
                                    Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Function) {
      uint32_t Id = static_cast<uint32_t>(Args[Index].ID);
      if (Id >= Sema.Module.Functions.size())
        return {};
      semir::TypeId PointerType =
          Type.isValid() ? Type : Sema.Module.Types.addPointer(0);
      semir::ConstantId Constant =
          Sema.Module.Constants.addFunction(PointerType, semir::FunctionId(Id));
      return Sema.Module.Values.add(semir::ValueKind::Constant, PointerType,
                                    Constant.getRawEncoding());
    }
    if (Args[Index].ValueKind == ProcValue::Kind::Symbol) {
      llvm::StringRef Name = Args[Index].Text;
      auto Global = Sema.GlobalNames.find(Name);
      if (Global != Sema.GlobalNames.end()) {
        uint32_t Id = Global->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Sema.Module.Types.addPointer(0);
        semir::ConstantId Constant =
            Sema.Module.Constants.addGlobal(PointerType, semir::GlobalId(Id));
        return Sema.Module.Values.add(semir::ValueKind::Constant, PointerType,
                                      Constant.getRawEncoding());
      }
      auto Function = Sema.FunctionNames.find(Name);
      if (Function != Sema.FunctionNames.end()) {
        uint32_t Id = Function->second.getRawEncoding();
        semir::TypeId PointerType =
            Type.isValid() ? Type : Sema.Module.Types.addPointer(0);
        semir::ConstantId Constant = Sema.Module.Constants.addFunction(
            PointerType, semir::FunctionId(Id));
        return Sema.Module.Values.add(semir::ValueKind::Constant, PointerType,
                                      Constant.getRawEncoding());
      }
      Sema.error(DiagnosticID::err_unknown_symbol, Location, {Name.str()});
    }
    return {};
  }

  Impl &Sema;
  llvm::SmallVectorImpl<ProcValue> &Args;
  TokenIndex Location;
};

} // namespace pllvm

#endif // PLLVM_SEMA_SEMAPROCMACROCONTEXT_H
