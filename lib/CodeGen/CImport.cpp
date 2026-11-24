// SPDX-License-Identifier: Apache-2.0
#include "pllvm/CodeGen/CImport.h"

#include "pllvm/Support/Version.h"

#include "clang-c/Index.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace pllvm::codegen {

static uint64_t hashHeaderContents(llvm::StringRef Contents) {
  uint64_t Hash = 1469598103934665603ull;
  Hash ^= Contents.size();
  Hash *= 1099511628211ull;
  for (char C : Contents) {
    Hash ^= static_cast<unsigned char>(C);
    Hash *= 1099511628211ull;
  }
  return Hash;
}

static std::string decodeCStringLiteral(llvm::StringRef Text) {
  if (Text.size() >= 2 && ((Text.front() == '"' && Text.back() == '"') ||
                           (Text.front() == '\'' && Text.back() == '\'')))
    Text = Text.slice(1, Text.size() - 1);
  std::string Result;
  for (size_t I = 0; I < Text.size(); ++I) {
    char C = Text[I];
    if (C != '\\' || I + 1 >= Text.size()) {
      Result.push_back(C);
      continue;
    }
    char Escape = Text[++I];
    switch (Escape) {
    case 'n':
      Result.push_back('\n');
      break;
    case 'r':
      Result.push_back('\r');
      break;
    case 't':
      Result.push_back('\t');
      break;
    case '0':
      Result.push_back('\0');
      break;
    case '\\':
    case '"':
    case '\'':
      Result.push_back(Escape);
      break;
    case 'x': {
      unsigned Value = 0;
      size_t Digits = 0;
      while (I + 1 < Text.size() && Digits != 2 &&
             llvm::isHexDigit(Text[I + 1])) {
        int Digit = llvm::hexDigitValue(Text[++I]);
        Value = Value * 16 + static_cast<unsigned>(Digit);
        ++Digits;
      }
      Result.push_back(static_cast<char>(Value));
      break;
    }
    default:
      Result.push_back(Escape);
      break;
    }
  }
  return Result;
}

struct CImporter::Impl {
  Impl(semir::Module &Module, CImportOptions CImportOpts, CImportHooks &Hooks,
       DiagnosticEngine &Diagnostics)
      : Module(Module), Options(std::move(CImportOpts)), Hooks(Hooks),
        Diagnostics(Diagnostics) {
    std::string Triple = Options.TargetTriple;
    if (Triple.empty())
      Triple = llvm::sys::getDefaultTargetTriple();
    PointerWidth = llvm::Triple(Triple).isArch64Bit() ? 64 : 32;
  }

  semir::Module &Module;
  CImportOptions Options;
  llvm::StringSet<> SkippedMacros;
  CImportHooks &Hooks;
  DiagnosticEngine &Diagnostics;
  unsigned PointerWidth = 64;
  llvm::StringMap<semir::TypeId> CRecordTypes;
  llvm::DenseSet<uint32_t> FilledCRecordTypes;
  llvm::StringMap<int64_t> CMacroIntegers;
  std::string CRecordNamespace;

  uint64_t getTypeSize(semir::TypeId Type) const {
    return semir::getTypeSize(Module, Type, PointerWidth);
  }

  semir::TypeId convertCType(CXType Type);
  enum class CAbiClass : uint8_t { None, Integer, SSE, Memory };
  struct CAbiClassInfo {
    llvm::SmallVector<CAbiClass, 2> Classes;
    llvm::SmallVector<unsigned, 2> FloatCounts;
    llvm::SmallVector<unsigned, 2> DoubleCounts;
    llvm::SmallVector<uint64_t, 2> Coverage;
    bool Unsupported = false;
  };
  void classifyCAbi(CXType Type, uint64_t Offset, CAbiClassInfo &Info);
  CAbiTarget cAbiTarget() const;
  struct CAbiLeaf {
    CXType Type;
    uint64_t Offset = 0;
    uint64_t Size = 0;
  };
  bool collectCAbiLeaves(CXType Type, uint64_t Offset,
                         llvm::SmallVectorImpl<CAbiLeaf> &Leaves,
                         unsigned Depth = 0);
  CAbiInfo classifyCAggregate(CXType Type, bool IsReturn,
                              semir::TypeId Logical = semir::TypeId());
  bool isCAbiAggregate(semir::TypeId Type) const;
  bool buildCAbiSource(semir::TypeId ReturnType,
                       llvm::ArrayRef<semir::TypeId> Params,
                       std::string &Source, std::string &Error);
  bool classifyCAbiSignature(semir::TypeId ReturnType,
                             llvm::ArrayRef<semir::TypeId> Params,
                             CAbiInfo &ReturnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi);
  semir::AttributeId makeCAbiExtensionAttribute(semir::TypeId Type);
  semir::AttributeId makeCImportExtensionAttribute(CXType Type, bool Parameter);
  void addTargetExtensionAttributes(semir::Function &Function);
  void createCExportWrapper(semir::FunctionId SourceId,
                            llvm::ArrayRef<CAbiInfo> ParameterAbi,
                            CAbiInfo ReturnAbi);
  semir::FunctionId
  createCAbiWrapper(semir::FunctionId RealFunction, semir::TypeId RealType,
                    llvm::ArrayRef<semir::TypeId> LogicalParams,
                    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
                    llvm::StringRef SourceName);
  struct CRecordLayout {
    llvm::SmallVector<semir::TypeId, 0> Fields;
    bool Packed = false;
  };
  void makeStorageFields(uint64_t Size, uint64_t Align,
                         llvm::SmallVectorImpl<semir::TypeId> &Fields);
  CRecordLayout buildCRecordLayout(CXType Type);
  void importCRecord(CXCursor Cursor, llvm::StringRef NameSpace);
  void importCEnum(CXCursor Cursor, llvm::StringRef NameSpace);
  void importCTypedef(CXCursor Cursor, llvm::StringRef NameSpace);
  void importCVar(CXCursor Cursor, llvm::StringRef NameSpace);
  void importCMacro(CXTranslationUnit Unit, CXCursor Cursor,
                    llvm::StringRef NameSpace);
  void importCDeclarations(CXTranslationUnit Unit, llvm::StringRef NameSpace,
                           llvm::StringRef HeaderPath);
  void importCHeaders(llvm::ArrayRef<std::string> Headers,
                      llvm::StringRef NameSpace);
};

void CImporter::Impl::makeStorageFields(
    uint64_t Size, uint64_t Align,
    llvm::SmallVectorImpl<semir::TypeId> &Fields) {
  if (Size == 0)
    Size = 1;
  semir::TypeId Byte = Module.Types.addInteger(8);
  Fields.push_back(Module.Types.addArray(Byte, Size));
  if (Align <= 1 || (Align != 2 && Align != 4 && Align != 8 && Align != 16))
    return;
  semir::TypeId Unit =
      Module.Types.addInteger(static_cast<unsigned>(Align * 8));
  Fields.push_back(Module.Types.addArray(Unit, 0));
}

CImporter::Impl::CRecordLayout
CImporter::Impl::buildCRecordLayout(CXType Type) {
  CRecordLayout Layout;
  long long SizeValue = clang_Type_getSizeOf(Type);
  long long AlignValue = clang_Type_getAlignOf(Type);
  uint64_t Size = static_cast<uint64_t>(SizeValue > 0 ? SizeValue : 0);
  uint64_t Align = static_cast<uint64_t>(AlignValue > 0 ? AlignValue : 1);
  struct Field {
    semir::TypeId Type;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    uint64_t Align = 1;
    bool BitField = false;
  };
  llvm::SmallVector<Field, 0> Fields;
  struct Context {
    CImporter::Impl *Self;
    llvm::SmallVectorImpl<Field> *Fields;
  };
  Context FieldsContext{this, &Fields};
  auto TypedVisitor = [](CXCursor Cursor, CXClientData Data) {
    Context &VisitContext = *static_cast<Context *>(Data);
    Field Field;
    CXType FieldType = clang_getCursorType(Cursor);
    Field.Type = VisitContext.Self->convertCType(FieldType);
    long long FieldSize = clang_Type_getSizeOf(FieldType);
    long long FieldAlign = clang_Type_getAlignOf(FieldType);
    Field.Size = static_cast<uint64_t>(FieldSize > 0 ? FieldSize : 0);
    Field.Align = static_cast<uint64_t>(FieldAlign > 0 ? FieldAlign : 1);
    long long Offset = clang_Cursor_getOffsetOfField(Cursor);
    Field.Offset = static_cast<uint64_t>(Offset > 0 ? Offset : 0) / 8;
    Field.BitField = clang_Cursor_isBitField(Cursor) != 0;
    VisitContext.Fields->push_back(Field);
    return CXVisit_Continue;
  };
  clang_Type_visitFields(Type, TypedVisitor, &FieldsContext);

  bool IsUnion =
      clang_getCursorKind(clang_getTypeDeclaration(Type)) == CXCursor_UnionDecl;
  bool HasBitField = false;
  bool HasFlexible = false;
  for (const Field &Field : Fields) {
    HasBitField |= Field.BitField;
    if (Field.Size == 0)
      HasFlexible = true;
  }
  if (IsUnion || HasBitField || Fields.empty() || Size == 0 || HasFlexible) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    return Layout;
  }

  auto AlignUp = [](uint64_t Value, uint64_t Alignment) {
    if (Alignment <= 1)
      return Value;
    return (Value + Alignment - 1) / Alignment * Alignment;
  };
  uint64_t PackedOffset = 0;
  uint64_t NaturalOffset = 0;
  uint64_t MaxAlign = 1;
  bool PackedMatches = true;
  bool NaturalMatches = true;
  uint64_t PackedSize = 0;
  uint64_t NaturalSize = 0;
  for (const Field &Field : Fields) {
    PackedMatches &= Field.Offset == PackedOffset;
    NaturalOffset = AlignUp(NaturalOffset, Field.Align);
    NaturalMatches &= Field.Offset == NaturalOffset;
    PackedOffset += Field.Size;
    NaturalOffset += Field.Size;
    PackedSize = PackedOffset;
    NaturalSize = NaturalOffset;
    MaxAlign = std::max(MaxAlign, Field.Align);
  }
  NaturalSize = AlignUp(NaturalSize, MaxAlign);
  if (PackedMatches && Size == PackedSize && Align == 1) {
    Layout.Packed = true;
  } else if (!(NaturalMatches && Size == NaturalSize && Align == MaxAlign)) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    return Layout;
  }
  for (const Field &Field : Fields)
    Layout.Fields.push_back(Field.Type);
  return Layout;
}

semir::TypeId CImporter::Impl::convertCType(CXType Type) {
  Type = clang_getCanonicalType(Type);
  switch (Type.kind) {
  case CXType_Void:
    return Module.VoidType;
  case CXType_Bool:
    return Module.Types.addInteger(1);
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
    return Module.Types.addInteger(8);
  case CXType_Short:
  case CXType_UShort:
  case CXType_Char16:
    return Module.Types.addInteger(16);
  case CXType_Int:
  case CXType_UInt:
  case CXType_Char32:
    return Module.Types.addInteger(32);
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128: {
    long long Size = clang_Type_getSizeOf(Type);
    return Module.Types.addInteger(Size > 0 ? static_cast<unsigned>(Size * 8)
                                            : 64);
  }
  case CXType_Float:
    return Module.Types.addFloat(semir::FloatKind::Float);
  case CXType_Double:
    return Module.Types.addFloat(semir::FloatKind::Double);
  case CXType_LongDouble: {
    llvm::Triple Triple(Options.TargetTriple.empty()
                            ? llvm::sys::getDefaultTargetTriple()
                            : Options.TargetTriple);
    long long Size = clang_Type_getSizeOf(Type);
    if (Size == 8)
      return Module.Types.addFloat(semir::FloatKind::Double);
    if (Triple.isPPC())
      return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
    if (Triple.isX86())
      return Module.Types.addFloat(semir::FloatKind::X86_FP80);
    return Module.Types.addFloat(semir::FloatKind::FP128);
  }
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
    return Module.Types.addPointer(0);
  case CXType_Enum: {
    CXString Spelling = clang_getTypeSpelling(Type);
    std::string Name = clang_getCString(Spelling);
    clang_disposeString(Spelling);
    std::string Key = CRecordNamespace + ":" + Name;
    auto Existing = CRecordTypes.find(Key);
    if (Existing != CRecordTypes.end())
      return Existing->second;
    CXCursor Declaration = clang_getTypeDeclaration(Type);
    CXType Underlying = clang_getEnumDeclIntegerType(Declaration);
    semir::TypeId Result = Underlying.kind == CXType_Invalid
                               ? Module.Types.addInteger(32)
                               : convertCType(Underlying);
    CRecordTypes[Key] = Result;
    return Result;
  }
  case CXType_Elaborated:
    return convertCType(clang_Type_getNamedType(Type));
  case CXType_Attributed:
    return convertCType(clang_Type_getModifiedType(Type));
  case CXType_ConstantArray: {
    CXType Element = clang_getArrayElementType(Type);
    long long Count = clang_getArraySize(Type);
    return Count > 0 ? Module.Types.addArray(convertCType(Element),
                                             static_cast<uint64_t>(Count))
                     : Module.Types.addPointer(0);
  }
  case CXType_IncompleteArray:
  case CXType_VariableArray:
    return Module.Types.addPointer(0);
  case CXType_Vector: {
    CXType Element = clang_getElementType(Type);
    long long Count = clang_getNumElements(Type);
    return Count > 0
               ? Module.Types.addVector(convertCType(Element),
                                        static_cast<uint64_t>(Count), false)
               : Module.Types.addInteger(32);
  }
  case CXType_FunctionProto: {
    semir::TypeId Result = convertCType(clang_getResultType(Type));
    llvm::SmallVector<semir::TypeId, 0> Parameters;
    int ArgumentCount = clang_getNumArgTypes(Type);
    for (int I = 0; I < ArgumentCount; ++I)
      Parameters.push_back(convertCType(clang_getArgType(Type, I)));
    return Module.Types.addFunction(Result, Parameters,
                                    clang_isFunctionTypeVariadic(Type) != 0);
  }
  case CXType_Record: {
    CXString Spelling = clang_getTypeSpelling(Type);
    std::string Name = clang_getCString(Spelling);
    clang_disposeString(Spelling);
    if (Name.empty())
      Name = "anonymous";
    std::string Key = CRecordNamespace + ":" + Name;
    auto Existing = CRecordTypes.find(Key);
    if (Existing != CRecordTypes.end())
      return Existing->second;
    CRecordLayout Layout = buildCRecordLayout(Type);
    semir::TypeId Record =
        Module.Types.addStruct(Layout.Fields, Layout.Packed, semir::NameId());
    CRecordTypes[Key] = Record;
    return Record;
  }
  default:
    return Module.Types.addInteger(32);
  }
}

void CImporter::Impl::classifyCAbi(CXType Type, uint64_t Offset,
                                   CAbiClassInfo &Info) {
  Type = clang_getCanonicalType(Type);
  uint64_t Size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(Type)));
  size_t First = static_cast<size_t>(Offset / 8);
  size_t Last =
      static_cast<size_t>((Offset + std::max<uint64_t>(Size, 1) - 1) / 8);
  if (Info.Classes.size() <= Last) {
    Info.Classes.resize(Last + 1, CAbiClass::None);
    Info.FloatCounts.resize(Last + 1, 0);
    Info.DoubleCounts.resize(Last + 1, 0);
    Info.Coverage.resize(Last + 1, 0);
  }
  auto Cover = [&]() {
    for (size_t I = First; I <= Last; ++I) {
      uint64_t ChunkStart = I * 8;
      uint64_t End = std::min<uint64_t>(Offset + std::max<uint64_t>(Size, 1),
                                        ChunkStart + 8);
      if (End > ChunkStart)
        Info.Coverage[I] =
            std::max<uint64_t>(Info.Coverage[I], End - ChunkStart);
    }
  };
  auto Merge = [](CAbiClass Lhs, CAbiClass Rhs) {
    if (Lhs == CAbiClass::Memory || Rhs == CAbiClass::Memory)
      return CAbiClass::Memory;
    if (Lhs == CAbiClass::None)
      return Rhs;
    if (Rhs == CAbiClass::None)
      return Lhs;
    if (Lhs == CAbiClass::Integer || Rhs == CAbiClass::Integer)
      return CAbiClass::Integer;
    return CAbiClass::SSE;
  };
  switch (Type.kind) {
  case CXType_Float:
  case CXType_Double: {
    Cover();
    for (size_t I = First; I <= Last; ++I)
      Info.Classes[I] = Merge(Info.Classes[I], CAbiClass::SSE);
    if (Type.kind == CXType_Float)
      ++Info.FloatCounts[First];
    else
      ++Info.DoubleCounts[First];
    return;
  }
  case CXType_LongDouble:
  case CXType_Complex:
  case CXType_Float128:
    Info.Unsupported = true;
    return;
  case CXType_Record: {
    CXCursor Declaration = clang_getTypeDeclaration(Type);
    bool IsUnion = clang_getCursorKind(Declaration) == CXCursor_UnionDecl;
    struct Context {
      CImporter::Impl *Self;
      uint64_t Offset;
      bool IsUnion;
      CAbiClassInfo *Info;
    } CAbiContext{this, Offset, IsUnion, &Info};
    auto Visitor = [](CXCursor Cursor, CXClientData Data) {
      Context &VisitContext = *static_cast<Context *>(Data);
      uint64_t FieldOffset = VisitContext.Offset;
      if (!VisitContext.IsUnion) {
        long long Bits = clang_Cursor_getOffsetOfField(Cursor);
        if (Bits < 0) {
          VisitContext.Info->Unsupported = true;
          return CXVisit_Continue;
        }
        FieldOffset += static_cast<uint64_t>(Bits) / 8;
      }
      if (clang_Cursor_isBitField(Cursor)) {
        size_t Index = static_cast<size_t>(FieldOffset / 8);
        if (VisitContext.Info->Classes.size() <= Index) {
          VisitContext.Info->Classes.resize(Index + 1, CAbiClass::None);
          VisitContext.Info->FloatCounts.resize(Index + 1, 0);
          VisitContext.Info->DoubleCounts.resize(Index + 1, 0);
          VisitContext.Info->Coverage.resize(Index + 1, 0);
        }
        VisitContext.Info->Coverage[Index] = 8;
        VisitContext.Info->Classes[Index] = CAbiClass::Integer;
        return CXVisit_Continue;
      }
      VisitContext.Self->classifyCAbi(clang_getCursorType(Cursor), FieldOffset,
                                      *VisitContext.Info);
      return CXVisit_Continue;
    };
    clang_Type_visitFields(Type, Visitor, &CAbiContext);
    return;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType Element = clang_getArrayElementType(Type);
    long long Count = clang_getArraySize(Type);
    uint64_t ElementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(Element)));
    if (Count < 0 || ElementSize == 0) {
      Info.Unsupported = true;
      return;
    }
    for (long long I = 0; I < Count; ++I)
      classifyCAbi(Element, Offset + static_cast<uint64_t>(I) * ElementSize,
                   Info);
    return;
  }
  case CXType_Elaborated:
    classifyCAbi(clang_Type_getNamedType(Type), Offset, Info);
    return;
  case CXType_Attributed:
    classifyCAbi(clang_Type_getModifiedType(Type), Offset, Info);
    return;
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
  case CXType_Enum:
  case CXType_Bool:
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
  case CXType_Short:
  case CXType_UShort:
  case CXType_Int:
  case CXType_UInt:
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128:
    Cover();
    for (size_t I = First; I <= Last; ++I)
      Info.Classes[I] = Merge(Info.Classes[I], CAbiClass::Integer);
    return;
  default:
    Info.Unsupported = true;
    return;
  }
}

CAbiTarget CImporter::Impl::cAbiTarget() const {
  std::string Target = Options.TargetTriple;
  if (Target.empty())
    Target = llvm::sys::getDefaultTargetTriple();
  llvm::Triple Triple(Target);
  if (Triple.isX86()) {
    if (!Triple.isArch64Bit())
      return CAbiTarget::X86_32;
    return Triple.isOSWindows() ? CAbiTarget::Win64 : CAbiTarget::X86_64;
  }
  if (Triple.isAArch64())
    return CAbiTarget::AArch64;
  if (Triple.isARM())
    return CAbiTarget::ARM32;
  if (Triple.isRISCV())
    return Triple.isArch64Bit() ? CAbiTarget::RISCV64 : CAbiTarget::RISCV32;
  if (Triple.isPPC() && Triple.isArch64Bit())
    return CAbiTarget::PPC64;
  return CAbiTarget::Other;
}

bool CImporter::Impl::collectCAbiLeaves(CXType Type, uint64_t Offset,
                                        llvm::SmallVectorImpl<CAbiLeaf> &Leaves,
                                        unsigned Depth) {
  if (Depth > 32)
    return false;
  Type = clang_getCanonicalType(Type);
  uint64_t Size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(Type)));
  auto AddLeaf = [&](CXType Leaf) {
    CAbiLeaf Entry;
    Entry.Type = Leaf;
    Entry.Offset = Offset;
    Entry.Size = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(Leaf)));
    Leaves.push_back(Entry);
  };
  switch (Type.kind) {
  case CXType_Float:
  case CXType_Double:
  case CXType_Int:
  case CXType_UInt:
  case CXType_Short:
  case CXType_UShort:
  case CXType_Long:
  case CXType_ULong:
  case CXType_LongLong:
  case CXType_ULongLong:
  case CXType_Int128:
  case CXType_UInt128:
  case CXType_Char_S:
  case CXType_Char_U:
  case CXType_SChar:
  case CXType_UChar:
  case CXType_Bool:
  case CXType_Enum:
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
    AddLeaf(Type);
    return true;
  case CXType_Record: {
    CXCursor Declaration = clang_getTypeDeclaration(Type);
    if (clang_getCursorKind(Declaration) == CXCursor_UnionDecl)
      return false;
    struct Context {
      CImporter::Impl *Self;
      uint64_t Offset;
      llvm::SmallVectorImpl<CAbiLeaf> *Leaves;
      bool Supported;
    } LeavesContext{this, Offset, &Leaves, true};
    auto Visitor = [](CXCursor Cursor, CXClientData Data) {
      Context &VisitContext = *static_cast<Context *>(Data);
      if (clang_Cursor_isBitField(Cursor)) {
        VisitContext.Supported = false;
        return CXVisit_Continue;
      }
      long long Bits = clang_Cursor_getOffsetOfField(Cursor);
      if (Bits < 0) {
        VisitContext.Supported = false;
        return CXVisit_Continue;
      }
      if (!VisitContext.Self->collectCAbiLeaves(
              clang_getCursorType(Cursor),
              VisitContext.Offset + static_cast<uint64_t>(Bits) / 8,
              *VisitContext.Leaves, 0))
        VisitContext.Supported = false;
      return CXVisit_Continue;
    };
    clang_Type_visitFields(Type, Visitor, &LeavesContext);
    return LeavesContext.Supported;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType Element = clang_getArrayElementType(Type);
    long long Count = clang_getArraySize(Type);
    uint64_t ElementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(Element)));
    if (Count < 0 || ElementSize == 0)
      return false;
    for (long long I = 0; I < Count; ++I)
      if (!collectCAbiLeaves(Element,
                             Offset + static_cast<uint64_t>(I) * ElementSize,
                             Leaves, Depth + 1))
        return false;
    return true;
  }
  case CXType_Elaborated:
    return collectCAbiLeaves(clang_Type_getNamedType(Type), Offset, Leaves,
                             Depth + 1);
  case CXType_Attributed:
    return collectCAbiLeaves(clang_Type_getModifiedType(Type), Offset, Leaves,
                             Depth + 1);
  default:
    (void)Size;
    return false;
  }
}

CAbiInfo CImporter::Impl::classifyCAggregate(CXType Type, bool IsReturn,
                                             semir::TypeId Logical) {
  CAbiInfo Info;
  Info.LogicalType = Logical.isValid() ? Logical : convertCType(Type);
  CXType Canonical = clang_getCanonicalType(Type);
  if (Canonical.kind != CXType_Record && Canonical.kind != CXType_Complex)
    return Info;
  Info.Aggregate = true;
  Info.Size = static_cast<uint64_t>(
      std::max<long long>(0, clang_Type_getSizeOf(Canonical)));
  Info.Align = static_cast<uint64_t>(
      std::max<long long>(1, clang_Type_getAlignOf(Canonical)));
  if (Info.Size == 0) {
    Info.Supported = false;
    return Info;
  }
  Info.StorageSize = Info.Size;

  auto SetMemoryAbi = [&]() {
    if (IsReturn) {
      Info.SRet = true;
      Info.AbiReturn = Module.VoidType;
    } else {
      Info.ByVal = true;
    }
  };
  auto SetIntegerCoercion = [&](uint64_t Size) {
    semir::TypeId Part;
    if (Size <= 8) {
      Part = Module.Types.addInteger(static_cast<unsigned>(Size * 8));
    } else {
      semir::TypeId I64 = Module.Types.addInteger(64);
      Part = Module.Types.addArray(I64, 2);
      Info.StorageSize = std::max<uint64_t>(Info.StorageSize, 16);
    }
    Info.ParamParts.push_back(CAbiPart{Part, 0});
    if (IsReturn) {
      Info.ReturnParts.push_back(CAbiPart{Part, 0});
      Info.AbiReturn = Part;
    }
  };
  auto AddStructReturn = [&]() {
    if (!IsReturn)
      return;
    if (Info.ReturnParts.size() == 1) {
      Info.AbiReturn = Info.ReturnParts[0].Type;
      return;
    }
    llvm::SmallVector<semir::TypeId, 2> Types;
    for (const CAbiPart &Part : Info.ReturnParts)
      Types.push_back(Part.Type);
    Info.AbiReturn = Module.Types.addStruct(Types, false, semir::NameId());
  };

  auto SetIntegerParts = [&](uint64_t Size, unsigned UnitBits) {
    unsigned UnitBytes = UnitBits / 8;
    if (UnitBytes == 0)
      UnitBytes = 1;
    uint64_t Offset = 0;
    while (Offset < Size) {
      uint64_t Bytes = std::min<uint64_t>(UnitBytes, Size - Offset);
      unsigned Bits = static_cast<unsigned>(Bytes * 8);
      semir::TypeId Part = Module.Types.addInteger(Bits);
      Info.ParamParts.push_back(CAbiPart{Part, Offset});
      if (IsReturn)
        Info.ReturnParts.push_back(CAbiPart{Part, Offset});
      Offset += Bytes;
    }
    Info.StorageSize = std::max<uint64_t>(Info.StorageSize, Size);
    if (IsReturn)
      AddStructReturn();
  };

  auto SetWordParts = [&](uint64_t Size, unsigned UnitBits) {
    unsigned UnitBytes = UnitBits / 8;
    if (UnitBytes == 0)
      UnitBytes = 1;
    uint64_t Offset = 0;
    while (Offset < Size) {
      semir::TypeId Part = Module.Types.addInteger(UnitBits);
      Info.ParamParts.push_back(CAbiPart{Part, Offset});
      if (IsReturn)
        Info.ReturnParts.push_back(CAbiPart{Part, Offset});
      Offset += UnitBytes;
    }
    Info.StorageSize = std::max<uint64_t>(Info.StorageSize, Size);
    if (IsReturn)
      AddStructReturn();
  };

  CAbiTarget Target = cAbiTarget();
  if (Target == CAbiTarget::X86_64) {
    CAbiClassInfo Classes;
    classifyCAbi(Canonical, 0, Classes);
    if (Classes.Unsupported || Classes.Classes.empty()) {
      Info.Supported = false;
      return Info;
    }
    for (size_t I = 0; I != Classes.Classes.size(); ++I) {
      if (Classes.Classes[I] == CAbiClass::Memory ||
          Classes.Classes[I] == CAbiClass::None) {
        Info.Supported = false;
        return Info;
      }
    }
    if (Info.Size > 16) {
      SetMemoryAbi();
      return Info;
    }

    semir::TypeId FloatType = Module.Types.addFloat(semir::FloatKind::Float);
    semir::TypeId DoubleType = Module.Types.addFloat(semir::FloatKind::Double);
    auto ChunkType = [&](size_t Index) -> semir::TypeId {
      CAbiClass Kind = Classes.Classes[Index];
      if (Kind == CAbiClass::Integer) {
        uint64_t Bytes = Info.Size - Index * 8;
        if (Classes.Classes.size() > 1 && Classes.Coverage[Index] != 0)
          Bytes = std::min<uint64_t>(Bytes, Classes.Coverage[Index]);
        unsigned Bits = static_cast<unsigned>(
            std::max<uint64_t>(8, std::min<uint64_t>(64, Bytes * 8)));
        return Module.Types.addInteger(Bits);
      }
      if (Classes.DoubleCounts[Index] != 0)
        return DoubleType;
      if (Classes.FloatCounts[Index] >= 2)
        return Module.Types.addVector(FloatType, 2, false);
      return FloatType;
    };
    for (size_t I = 0; I != Classes.Classes.size(); ++I) {
      CAbiPart Part{ChunkType(I), I * 8};
      Info.ParamParts.push_back(Part);
      Info.ReturnParts.push_back(Part);
    }
    AddStructReturn();
    return Info;
  }

  if (Target == CAbiTarget::Win64) {
    bool Direct =
        Info.Size == 1 || Info.Size == 2 || Info.Size == 4 || Info.Size == 8;
    if (Direct)
      SetIntegerCoercion(Info.Size);
    else
      SetMemoryAbi();
    return Info;
  }

  if (Target == CAbiTarget::X86_32) {
    if (IsReturn) {
      SetMemoryAbi();
      return Info;
    }
    if (Info.Size == 4 || Info.Size == 8)
      SetIntegerParts(Info.Size, 32);
    else
      SetMemoryAbi();
    return Info;
  }

  llvm::SmallVector<CAbiLeaf, 8> Leaves;
  bool LeavesSupported = collectCAbiLeaves(Canonical, 0, Leaves);
  if (Target == CAbiTarget::ARM32) {
    if (LeavesSupported && !Leaves.empty() && Leaves.size() <= 4) {
      bool Homogeneous = true;
      CXType Element = clang_getCanonicalType(Leaves[0].Type);
      bool Floating =
          Element.kind == CXType_Float || Element.kind == CXType_Double;
      for (const CAbiLeaf &Leaf : Leaves) {
        CXType LeafType = clang_getCanonicalType(Leaf.Type);
        if (!clang_equalTypes(LeafType, Element) ||
            Leaf.Type.kind != Element.kind)
          Homogeneous = false;
      }
      uint64_t ElementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(Element)));
      if (Floating && Homogeneous && ElementSize != 0 &&
          Info.Size == ElementSize * Leaves.size()) {
        Info.ParamParts.push_back(CAbiPart{Info.LogicalType, 0});
        Info.StorageSize =
            std::max<uint64_t>(Info.StorageSize, ElementSize * Leaves.size());
        if (IsReturn)
          Info.AbiReturn = Info.LogicalType;
        return Info;
      }
    }
    if (IsReturn) {
      if (Info.Size <= 4)
        SetWordParts(Info.Size, 32);
      else
        SetMemoryAbi();
      return Info;
    }
    if (Info.Size <= 8)
      SetWordParts(Info.Size, 32);
    else
      SetMemoryAbi();
    return Info;
  }

  if (Target == CAbiTarget::PPC64) {
    if (LeavesSupported && !Leaves.empty() && Info.Size <= 16) {
      bool Homogeneous = true;
      CXType Element = clang_getCanonicalType(Leaves[0].Type);
      bool Floating =
          Element.kind == CXType_Float || Element.kind == CXType_Double;
      for (const CAbiLeaf &Leaf : Leaves) {
        CXType LeafType = clang_getCanonicalType(Leaf.Type);
        if (!clang_equalTypes(LeafType, Element) ||
            Leaf.Type.kind != Element.kind)
          Homogeneous = false;
      }
      uint64_t ElementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(Element)));
      if (Floating && Homogeneous && ElementSize != 0 &&
          Info.Size == ElementSize * Leaves.size()) {
        semir::TypeId ElementType = convertCType(Element);
        semir::TypeId Array = Module.Types.addArray(ElementType, Leaves.size());
        Info.ParamParts.push_back(CAbiPart{Array, 0});
        Info.ReturnParts.push_back(CAbiPart{Array, 0});
        Info.StorageSize =
            std::max<uint64_t>(Info.StorageSize, ElementSize * Leaves.size());
        if (IsReturn)
          Info.AbiReturn = Array;
        return Info;
      }
    }
    if (Info.Size > 16)
      SetMemoryAbi();
    else
      SetIntegerCoercion(Info.Size);
    return Info;
  }

  if (Target == CAbiTarget::AArch64) {
    if (LeavesSupported && !Leaves.empty() && Leaves.size() <= 4) {
      bool Homogeneous = true;
      CXType Element = clang_getCanonicalType(Leaves[0].Type);
      bool Floating =
          Element.kind == CXType_Float || Element.kind == CXType_Double;
      for (const CAbiLeaf &Leaf : Leaves) {
        CXType LeafType = clang_getCanonicalType(Leaf.Type);
        if (!clang_equalTypes(LeafType, Element) ||
            Leaf.Type.kind != Element.kind)
          Homogeneous = false;
      }
      uint64_t ElementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(Element)));
      if (Floating && Homogeneous && ElementSize != 0 &&
          Info.Size == ElementSize * Leaves.size()) {
        semir::TypeId ElementType = convertCType(Element);
        semir::TypeId Array = Module.Types.addArray(ElementType, Leaves.size());
        Info.ParamParts.push_back(CAbiPart{Array, 0});
        Info.StorageSize =
            std::max<uint64_t>(Info.StorageSize, ElementSize * Leaves.size());
        Info.AlignStack = true;
        if (IsReturn)
          Info.AbiReturn = Info.LogicalType;
        return Info;
      }
    }
    if (Info.Size > 16) {
      SetMemoryAbi();
      return Info;
    }
    SetIntegerCoercion(Info.Size);
    return Info;
  }

  if (Target == CAbiTarget::RISCV64 || Target == CAbiTarget::RISCV32) {
    bool HasFloating = false;
    for (const CAbiLeaf &Leaf : Leaves) {
      CXType LeafType = clang_getCanonicalType(Leaf.Type);
      HasFloating |=
          LeafType.kind == CXType_Float || LeafType.kind == CXType_Double;
    }
    uint64_t RegisterBytes = Target == CAbiTarget::RISCV64 ? 16 : 8;
    if (LeavesSupported && !Leaves.empty() && Leaves.size() <= 2 &&
        HasFloating && Info.Size <= RegisterBytes) {
      for (const CAbiLeaf &Leaf : Leaves) {
        CAbiPart Part{convertCType(Leaf.Type), Leaf.Offset};
        Info.ParamParts.push_back(Part);
        Info.ReturnParts.push_back(Part);
        Info.StorageSize =
            std::max<uint64_t>(Info.StorageSize, Leaf.Offset + Leaf.Size);
      }
      AddStructReturn();
      return Info;
    }
    if (Info.Size > RegisterBytes) {
      SetMemoryAbi();
      return Info;
    }
    if (Target == CAbiTarget::RISCV32)
      SetIntegerParts(Info.Size, 32);
    else
      SetIntegerCoercion(Info.Size);
    return Info;
  }

  if (Info.Size > 16) {
    SetMemoryAbi();
    return Info;
  }
  SetIntegerCoercion(Info.Size);
  return Info;
}

bool CImporter::Impl::isCAbiAggregate(semir::TypeId Type) const {
  semir::TypeKind Kind = Module.Types.get(Type).Kind;
  return Kind == semir::TypeKind::Struct || Kind == semir::TypeKind::Array ||
         Kind == semir::TypeKind::Vector;
}

bool CImporter::Impl::buildCAbiSource(semir::TypeId ReturnType,
                                      llvm::ArrayRef<semir::TypeId> Params,
                                      std::string &Source, std::string &Error) {
  llvm::DenseMap<uint32_t, std::string> Names;
  std::string Declarations;
  unsigned Counter = 0;
  bool Supported = true;

  auto Fail = [&](llvm::StringRef Message) {
    if (Supported)
      Error = Message.str();
    Supported = false;
    return std::string("void");
  };
  std::function<std::string(semir::TypeId)> TypeName =
      [&](semir::TypeId Id) -> std::string {
    if (!Supported)
      return "void";
    const semir::Type &Type = Module.Types.get(Id);
    switch (Type.Kind) {
    case semir::TypeKind::Void:
      return "void";
    case semir::TypeKind::Integer:
      switch (Type.Data0) {
      case 1:
        return "_Bool";
      case 8:
        return "signed char";
      case 16:
        return "short";
      case 32:
        return "int";
      case 64:
        return "long long";
      case 128:
        return "__int128";
      default:
        return Fail("C export does not support integer width i" +
                    llvm::Twine(Type.Data0).str());
      }
    case semir::TypeKind::Float:
      switch (static_cast<semir::FloatKind>(Type.Data0)) {
      case semir::FloatKind::Float:
        return "float";
      case semir::FloatKind::Double:
        return "double";
      case semir::FloatKind::X86_FP80:
        return "long double";
      default:
        return Fail("C export does not support this floating-point type");
      }
    case semir::TypeKind::Pointer:
      return "void *";
    case semir::TypeKind::Array: {
      std::string Element = TypeName(semir::TypeId(Type.Data0));
      if (!Supported)
        return "void";
      std::string Name = "__pllvm_abi_array_" + llvm::Twine(Counter++).str();
      Declarations += "typedef " + Element + " " + Name + "[" +
                      llvm::Twine(Type.Data1).str() + "];\n";
      return Name;
    }
    case semir::TypeKind::Struct: {
      if (Type.Flags & 2)
        return Fail("C export does not support opaque structs");
      auto Existing = Names.find(Id.getRawEncoding());
      if (Existing != Names.end())
        return Existing->second;
      std::string Name = "__pllvm_abi_struct_" + llvm::Twine(Counter++).str();
      Names[Id.getRawEncoding()] = Name;
      llvm::ArrayRef<semir::TypeId> Fields =
          Module.Types.getTypeList(Type.Data0, Type.Data1);
      if (Fields.empty())
        return Fail("C export does not support empty structs");
      llvm::SmallVector<std::string, 4> FieldNames;
      for (semir::TypeId Field : Fields)
        FieldNames.push_back(TypeName(Field));
      if (!Supported)
        return "void";
      bool Packed = (Type.Flags & 1) != 0;
      if (Packed)
        Declarations += "#pragma pack(push, 1)\n";
      Declarations += "typedef struct { ";
      for (size_t I = 0; I != FieldNames.size(); ++I) {
        if (I)
          Declarations += " ";
        Declarations += FieldNames[I] + " f" + llvm::Twine(I).str() + ";";
      }
      Declarations += " } " + Name + ";\n";
      if (Packed)
        Declarations += "#pragma pack(pop)\n";
      return Name;
    }
    case semir::TypeKind::Vector:
      return Fail("C export does not support vector types");
    default:
      return Fail("C export does not support this type");
    }
  };

  semir::TypeKind ReturnKind = Module.Types.get(ReturnType).Kind;
  if (ReturnKind == semir::TypeKind::Array ||
      ReturnKind == semir::TypeKind::Vector) {
    Error = "C export does not support array or vector returns";
    return false;
  }
  std::string ReturnName = TypeName(ReturnType);
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  std::string Signature = ReturnName + " __pllvm_export_abi(";
  if (Params.empty())
    Signature += "void";
  for (size_t I = 0; I != Params.size(); ++I) {
    semir::TypeKind Kind = Module.Types.get(Params[I]).Kind;
    if (Kind == semir::TypeKind::Array || Kind == semir::TypeKind::Vector) {
      Error = "C export does not support array or vector parameters";
      Source = Declarations;
      return false;
    }
    if (I)
      Signature += ", ";
    Signature += TypeName(Params[I]) + " p" + llvm::Twine(I).str();
  }
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  Signature += ");\n";
  Source = Declarations + Signature;
  return true;
}

bool CImporter::Impl::classifyCAbiSignature(
    semir::TypeId ReturnType, llvm::ArrayRef<semir::TypeId> Params,
    CAbiInfo &ReturnAbi, llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  llvm::SmallVector<semir::TypeId, 0> LogicalParams(Params.begin(),
                                                    Params.end());
  ReturnAbi = CAbiInfo();
  ReturnAbi.LogicalType = ReturnType;
  ParameterAbi.clear();
  ParameterAbi.resize(LogicalParams.size());
  for (size_t I = 0; I != LogicalParams.size(); ++I)
    ParameterAbi[I].LogicalType = LogicalParams[I];
  bool Aggregate = isCAbiAggregate(ReturnType);
  for (semir::TypeId Param : LogicalParams)
    Aggregate |= isCAbiAggregate(Param);
  if (!Aggregate)
    return true;

  std::string Source;
  std::string Error;
  if (!buildCAbiSource(ReturnType, LogicalParams, Source, Error)) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot export C ABI signature: " + Error});
    return false;
  }

  std::string Triple = Options.TargetTriple;
  if (Triple.empty())
    Triple = llvm::sys::getDefaultTargetTriple();
  std::string Target = "-target";
  llvm::SmallVector<const char *, 8> Arguments;
  Arguments.push_back("-x");
  Arguments.push_back("c-header");
  Arguments.push_back(Target.c_str());
  Arguments.push_back(Triple.c_str());
  Arguments.push_back("-std=c11");

  CXIndex Index = clang_createIndex(0, 0);
  CXUnsavedFile Unsaved{"pllvm_c_export.c", Source.c_str(), Source.size()};
  CXTranslationUnit Unit = clang_parseTranslationUnit(
      Index, Unsaved.Filename, Arguments.data(),
      static_cast<int>(Arguments.size()), &Unsaved, 1, CXTranslationUnit_None);
  if (!Unit) {
    clang_disposeIndex(Index);
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot classify the C ABI of an exported function"});
    return false;
  }

  struct Context {
    CXCursor Function;
  } FunctionContext;
  FunctionContext.Function = clang_getNullCursor();
  auto Visitor = [](CXCursor Cursor, CXCursor, CXClientData Data) {
    Context &VisitContext = *static_cast<Context *>(Data);
    if (clang_getCursorKind(Cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXString Spelling = clang_getCursorSpelling(Cursor);
    bool Match =
        llvm::StringRef(clang_getCString(Spelling)) == "__pllvm_export_abi";
    clang_disposeString(Spelling);
    if (!Match)
      return CXChildVisit_Continue;
    VisitContext.Function = Cursor;
    return CXChildVisit_Break;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(Unit), Visitor,
                      &FunctionContext);

  bool Supported = !clang_Cursor_isNull(FunctionContext.Function);
  if (Supported) {
    CXType FunctionType = clang_getCursorType(FunctionContext.Function);
    ReturnAbi =
        classifyCAggregate(clang_getResultType(FunctionType), true, ReturnType);
    Supported &= ReturnAbi.Supported;
    int ArgumentCount = clang_getNumArgTypes(FunctionType);
    Supported &= ArgumentCount == static_cast<int>(LogicalParams.size());
    for (int I = 0; Supported && I < ArgumentCount; ++I) {
      ParameterAbi[I] = classifyCAggregate(clang_getArgType(FunctionType, I),
                                           false, LogicalParams[I]);
      Supported &= ParameterAbi[I].Supported;
    }
  }
  if (!Supported) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"unsupported C ABI for an exported aggregate"});
  }

  unsigned DiagnosticCount = clang_getNumDiagnostics(Unit);
  for (unsigned I = 0; I != DiagnosticCount; ++I) {
    CXDiagnostic Diagnostic = clang_getDiagnostic(Unit, I);
    if (clang_getDiagnosticSeverity(Diagnostic) >= CXDiagnostic_Error) {
      CXString Message = clang_getDiagnosticSpelling(Diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C ABI classifier: ") + clang_getCString(Message)});
      clang_disposeString(Message);
    }
    clang_disposeDiagnostic(Diagnostic);
  }
  clang_disposeTranslationUnit(Unit);
  clang_disposeIndex(Index);
  return Supported;
}

semir::AttributeId
CImporter::Impl::makeCAbiExtensionAttribute(semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind != semir::TypeKind::Integer)
    return semir::AttributeId();
  llvm::StringRef Name;
  switch (cAbiTarget()) {
  case CAbiTarget::RISCV64:
  case CAbiTarget::RISCV32:
    if (Record.Data0 == 1)
      Name = "zeroext";
    else if (Record.Data0 > 1 && Record.Data0 < 32)
      Name = "signext";
    break;
  case CAbiTarget::X86_64:
  case CAbiTarget::Win64:
  case CAbiTarget::X86_32:
    if (Record.Data0 == 1)
      Name = "zeroext";
    break;
  case CAbiTarget::AArch64:
  case CAbiTarget::ARM32:
  case CAbiTarget::PPC64:
  case CAbiTarget::Other:
    break;
  }
  if (Name.empty())
    return semir::AttributeId();
  semir::Attribute Attribute;
  Attribute.Kind = semir::AttributeKind::Enum;
  Attribute.Name = Module.Names.add(Name);
  return Module.Attributes.add(Attribute);
}

semir::AttributeId
CImporter::Impl::makeCImportExtensionAttribute(CXType Type, bool Parameter) {
  Type = clang_getCanonicalType(Type);
  CAbiTarget Target = cAbiTarget();
  llvm::StringRef Name;
  auto SignedInteger = [&](bool IsSigned) {
    if (Target == CAbiTarget::RISCV64)
      Name = IsSigned ? "signext" : "zeroext";
  };
  std::string TripleName = Options.TargetTriple;
  if (TripleName.empty())
    TripleName = llvm::sys::getDefaultTargetTriple();
  llvm::Triple Triple(TripleName);
  switch (Type.kind) {
  case CXType_Vector:
    if (Parameter && Target == CAbiTarget::X86_32 && Triple.isOSWindows())
      Name = "inreg";
    break;
  case CXType_Bool:
    if (Target == CAbiTarget::RISCV64 ||
        (Target == CAbiTarget::X86_64 && !Parameter))
      Name = "zeroext";
    break;
  case CXType_Char_S:
  case CXType_SChar:
  case CXType_Short:
    SignedInteger(true);
    break;
  case CXType_Char_U:
  case CXType_UChar:
  case CXType_UShort:
    SignedInteger(false);
    break;
  default:
    break;
  }
  if (Name.empty())
    return semir::AttributeId();
  semir::Attribute Attribute;
  Attribute.Kind = semir::AttributeKind::Enum;
  Attribute.Name = Module.Names.add(Name);
  return Module.Attributes.add(Attribute);
}

void CImporter::Impl::addTargetExtensionAttributes(semir::Function &Function) {
  if (Function.IsDeclaration || Function.HasCExport)
    return;
  CAbiTarget Target = cAbiTarget();
  auto HasExtension = [&](llvm::ArrayRef<semir::AttributeId> Attrs) {
    for (semir::AttributeId Id : Attrs) {
      llvm::StringRef Name = Module.Names.get(Module.Attributes.get(Id).Name);
      if (Name == "signext" || Name == "zeroext")
        return true;
    }
    return false;
  };
  auto Add = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                 semir::TypeId Type, bool Parameter) {
    const semir::Type &Record = Module.Types.get(Type);
    if (Record.Kind != semir::TypeKind::Integer || HasExtension(Attrs))
      return;
    llvm::StringRef Name;
    if (Target == CAbiTarget::RISCV64) {
      if (Record.Data0 == 1)
        Name = "zeroext";
      else if (Record.Data0 > 1 && Record.Data0 < 32)
        Name = "signext";
    } else if (Target == CAbiTarget::X86_64 && !Parameter &&
               Record.Data0 == 1) {
      Name = "zeroext";
    }
    if (Name.empty())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Enum;
    Attribute.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attribute));
  };
  const semir::Type &FunctionType = Module.Types.get(Function.Type);
  Add(Function.ReturnAttributes, semir::TypeId(FunctionType.Data0), false);
  Function.ParamAttributes.resize(Function.Params.size());
  for (size_t I = 0; I != Function.Params.size(); ++I) {
    semir::TypeId Type = Module.Values.get(Function.Params[I]).Type;
    Add(Function.ParamAttributes[I], Type, true);
  }
}

void CImporter::Impl::createCExportWrapper(
    semir::FunctionId SourceId, llvm::ArrayRef<CAbiInfo> ParameterAbi,
    CAbiInfo ReturnAbi) {
  semir::Function &Source = Module.Functions[SourceId.getRawEncoding()];
  std::string SourceName = Module.Names.get(Source.Name).str();
  std::string ExportName = Source.CExportName.isValid()
                               ? Module.Names.get(Source.CExportName).str()
                               : SourceName;
  const semir::Type SourceFunctionType = Module.Types.get(Source.Type);
  semir::TypeId LogicalReturn(SourceFunctionType.Data0);
  llvm::SmallVector<semir::TypeId, 0> LogicalParams(
      Module.Types
          .getTypeList(SourceFunctionType.Data1, SourceFunctionType.Data2)
          .begin(),
      Module.Types
          .getTypeList(SourceFunctionType.Data1, SourceFunctionType.Data2)
          .end());
  bool VarArg = (SourceFunctionType.Flags & 1) != 0;

  semir::TypeId SourceType = Source.Type;
  static unsigned ExportCounter = 0;
  std::string InternalName =
      "__pllvm_c_export_" + std::to_string(ExportCounter++) + "_" + SourceName;
  Source.Name = Module.Names.add(InternalName);
  Source.Link = semir::Linkage::Internal;
  Source.CExportName = Module.Names.add(ExportName);

  llvm::SmallVector<semir::TypeId, 8> AbiParams;
  if (ReturnAbi.SRet)
    AbiParams.push_back(Module.Types.addPointer(0));
  for (const CAbiInfo &Info : ParameterAbi) {
    if (!Info.Aggregate)
      AbiParams.push_back(Info.LogicalType);
    else if (Info.ByVal)
      AbiParams.push_back(Module.Types.addPointer(0));
    else
      for (const CAbiPart &Part : Info.ParamParts)
        AbiParams.push_back(Part.Type);
  }
  semir::TypeId AbiReturn =
      ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType;
  semir::TypeId AbiType =
      Module.Types.addFunction(AbiReturn, AbiParams, VarArg);

  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(ExportName);
  Wrapper.Type = AbiType;
  Wrapper.Link = semir::Linkage::External;
  Wrapper.IsDeclaration = false;
  Wrapper.IsExternal = true;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(Wrapper);
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  for (size_t I = 0; I != AbiParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, AbiParams[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(I)));
    Stored.ParamAttributes.emplace_back();
  }
  semir::BlockId BlockId =
      Module.Blocks.add(Module.Names.add("entry"), WrapperId);
  Stored.Blocks.push_back(BlockId);

  auto AddInstruction = [&](semir::Opcode Opcode, semir::TypeId Type,
                            llvm::ArrayRef<semir::ValueId> Operands,
                            uint32_t Extra0 = 0) {
    semir::InstId Inst = Module.Insts.add(Opcode, Type, Operands, NodeId());
    Module.Insts.getExtra(Inst).Extra0 = Extra0;
    Module.Blocks.addInstruction(BlockId, Inst);
    if (Type.isValid() &&
        Module.Types.get(Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                               Type, Inst.getRawEncoding());
      return std::make_pair(Inst, Value);
    }
    return std::make_pair(Inst, semir::ValueId());
  };
  auto IntegerConstant = [&](semir::TypeId Type, uint64_t Value) {
    semir::ConstantId Constant = Module.Constants.addInteger(
        Type, llvm::APInt(Module.Types.get(Type).Data0, Value));
    return Module.Values.add(semir::ValueKind::Constant, Type,
                             Constant.getRawEncoding());
  };
  auto MakeAlloca = [&](semir::TypeId Type, uint64_t Alignment) {
    semir::TypeId Pointer = Module.Types.addPointer(0);
    auto Result = AddInstruction(semir::Opcode::Alloca, Pointer, {},
                                 Type.getRawEncoding());
    Module.Insts.getExtra(Result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(Alignment, 1));
    return Result.second;
  };
  auto MakeAggregateAlloca = [&](semir::TypeId Logical, uint64_t Alignment,
                                 uint64_t StorageSize) {
    if (StorageSize <= getTypeSize(Logical))
      return MakeAlloca(Logical, std::max<uint64_t>(Alignment, 8));
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Storage = Module.Types.addArray(Byte, StorageSize);
    return MakeAlloca(Storage, std::max<uint64_t>(Alignment, 8));
  };
  auto Store = [&](semir::ValueId Value, semir::ValueId Pointer) {
    AddInstruction(semir::Opcode::Store, Module.VoidType, {Value, Pointer});
  };
  auto Load = [&](semir::TypeId Type, semir::ValueId Pointer) {
    return AddInstruction(semir::Opcode::Load, Type, {Pointer}).second;
  };
  semir::TypeId I8Type = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8Type.getRawEncoding())
        .second;
  };

  size_t AbiIndex = 0;
  auto AddAttribute = [&](size_t Index, semir::AttributeKind Kind,
                          llvm::StringRef Name, semir::TypeId Type,
                          uint64_t Value) {
    if (Index >= Stored.ParamAttributes.size())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = Kind;
    Attribute.Name = Module.Names.add(Name);
    Attribute.Type = Type;
    Attribute.Value = Value;
    Stored.ParamAttributes[Index].push_back(Module.Attributes.add(Attribute));
  };
  if (ReturnAbi.SRet) {
    AddAttribute(AbiIndex, semir::AttributeKind::Type, "sret", LogicalReturn,
                 0);
    AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                 semir::TypeId(), ReturnAbi.Align);
    ++AbiIndex;
  }
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Aggregate && Info.ByVal) {
      AddAttribute(AbiIndex, semir::AttributeKind::Type, "byval",
                   Info.LogicalType, 0);
      AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                   semir::TypeId(), Info.Align);
    }
    if (Info.AlignStack)
      AddAttribute(AbiIndex, semir::AttributeKind::Integer, "alignstack",
                   semir::TypeId(), 8);
    if (!Info.Aggregate) {
      semir::AttributeId Extension =
          makeCAbiExtensionAttribute(Info.LogicalType);
      if (Extension.isValid() && AbiIndex < Stored.ParamAttributes.size())
        Stored.ParamAttributes[AbiIndex].push_back(Extension);
    }
    AbiIndex += Info.Aggregate && !Info.ByVal ? Info.ParamParts.size() : 1;
  }
  if (!ReturnAbi.Aggregate) {
    semir::AttributeId Extension =
        makeCAbiExtensionAttribute(ReturnAbi.LogicalType);
    if (Extension.isValid())
      Stored.ReturnAttributes.push_back(Extension);
  }

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  AbiIndex = ReturnAbi.SRet ? 1 : 0;
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Info = ParameterAbi[I];
    if (!Info.Aggregate) {
      CallArguments.push_back(Stored.Params[AbiIndex++]);
      continue;
    }
    if (Info.ByVal) {
      CallArguments.push_back(Load(Info.LogicalType, Stored.Params[AbiIndex]));
      ++AbiIndex;
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Info.LogicalType, Info.Align, Info.StorageSize);
    for (const CAbiPart &Part : Info.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      Store(Stored.Params[AbiIndex++], Pointer);
    }
    CallArguments.push_back(Load(Info.LogicalType, Memory));
  }

  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, SourceType,
      Module.Constants.addFunction(SourceType, SourceId).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  auto Call = AddInstruction(semir::Opcode::Call, LogicalReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = SourceType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  auto ReturnVoid = [&]() {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  };
  if (ReturnAbi.SRet) {
    Store(Call.second, Stored.Params[0]);
    ReturnVoid();
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      Store(Call.second, Memory);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        semir::ValueId Result = Load(Part.Type, Pointer);
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
      } else {
        semir::ValueId Aggregate = Module.Values.add(
            semir::ValueKind::Constant, ReturnAbi.AbiReturn,
            Module.Constants
                .addSimple(semir::ConstantKind::Poison, ReturnAbi.AbiReturn)
                .getRawEncoding());
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          semir::ValueId Element = Load(Part.Type, Pointer);
          Aggregate =
              AddInstruction(semir::Opcode::InsertValue, ReturnAbi.AbiReturn,
                             {Aggregate, Element}, static_cast<uint32_t>(Index))
                  .second;
        }
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Aggregate});
      }
    }
  } else if (Module.Types.get(LogicalReturn).Kind == semir::TypeKind::Void) {
    ReturnVoid();
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
}

semir::FunctionId CImporter::Impl::createCAbiWrapper(
    semir::FunctionId RealFunction, semir::TypeId RealType,
    llvm::ArrayRef<semir::TypeId> LogicalParams,
    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
    llvm::StringRef SourceName) {
  static unsigned WrapperCounter = 0;
  std::string WrapperName = "__pllvm_c_abi_" +
                            std::to_string(WrapperCounter++) + "_" +
                            SourceName.str();
  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(WrapperName);
  Wrapper.Type =
      Module.Types.addFunction(ReturnAbi.LogicalType, LogicalParams, false);
  Wrapper.Link = semir::Linkage::Internal;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(Wrapper);
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, LogicalParams[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(I)));
    Stored.ParamAttributes.emplace_back();
  }
  semir::BlockId BlockId =
      Module.Blocks.add(Module.Names.add("entry"), WrapperId);
  Stored.Blocks.push_back(BlockId);

  auto AddInstruction = [&](semir::Opcode Opcode, semir::TypeId Type,
                            llvm::ArrayRef<semir::ValueId> Operands,
                            uint32_t Extra0 = 0) {
    semir::InstId Inst = Module.Insts.add(Opcode, Type, Operands, NodeId());
    Module.Insts.getExtra(Inst).Extra0 = Extra0;
    Module.Blocks.addInstruction(BlockId, Inst);
    if (Type.isValid() &&
        Module.Types.get(Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                               Type, Inst.getRawEncoding());
      return std::make_pair(Inst, Value);
    }
    return std::make_pair(Inst, semir::ValueId());
  };
  auto IntegerConstant = [&](semir::TypeId Type, uint64_t Value) {
    semir::ConstantId Constant = Module.Constants.addInteger(
        Type, llvm::APInt(Module.Types.get(Type).Data0, Value));
    return Module.Values.add(semir::ValueKind::Constant, Type,
                             Constant.getRawEncoding());
  };
  auto MakeAlloca = [&](semir::TypeId Type, uint64_t Alignment) {
    semir::TypeId Pointer = Module.Types.addPointer(0);
    auto Result = AddInstruction(semir::Opcode::Alloca, Pointer, {},
                                 Type.getRawEncoding());
    Module.Insts.getExtra(Result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(Alignment, 1));
    return Result.second;
  };
  auto MakeAggregateAlloca = [&](semir::TypeId Logical, uint64_t Alignment,
                                 uint64_t StorageSize) {
    if (StorageSize <= getTypeSize(Logical))
      return MakeAlloca(Logical, std::max<uint64_t>(Alignment, 8));
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Storage = Module.Types.addArray(Byte, StorageSize);
    return MakeAlloca(Storage, std::max<uint64_t>(Alignment, 8));
  };
  auto Store = [&](semir::ValueId Value, semir::ValueId Pointer) {
    AddInstruction(semir::Opcode::Store, Module.VoidType, {Value, Pointer});
  };
  auto Load = [&](semir::TypeId Type, semir::ValueId Pointer) {
    return AddInstruction(semir::Opcode::Load, Type, {Pointer}).second;
  };
  semir::TypeId I8 = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8.getRawEncoding())
        .second;
  };

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  if (ReturnAbi.SRet)
    CallArguments.push_back(MakeAggregateAlloca(
        ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize));
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Abi = ParameterAbi[I];
    if (!Abi.Aggregate) {
      CallArguments.push_back(Stored.Params[I]);
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Abi.LogicalType, Abi.Align, Abi.StorageSize);
    Store(Stored.Params[I], Memory);
    if (Abi.ByVal) {
      CallArguments.push_back(Memory);
      continue;
    }
    for (const CAbiPart &Part : Abi.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      CallArguments.push_back(Load(Part.Type, Pointer));
    }
  }

  semir::Function &Real = Module.Functions[RealFunction.getRawEncoding()];
  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, Real.Type,
      Module.Constants.addFunction(Real.Type, RealFunction).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  semir::TypeId CallReturn =
      ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType;
  auto Call = AddInstruction(semir::Opcode::Call, CallReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = RealType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  if (ReturnAbi.SRet) {
    semir::ValueId Result = Load(ReturnAbi.LogicalType, CallArguments[0]);
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        Store(Call.second, Pointer);
      } else {
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Value =
              AddInstruction(semir::Opcode::ExtractValue, Part.Type,
                             {Call.second}, static_cast<uint32_t>(Index))
                  .second;
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          Store(Value, Pointer);
        }
      }
      semir::ValueId Result = Load(ReturnAbi.LogicalType, Memory);
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
    }
  } else if (Module.Types.get(ReturnAbi.LogicalType).Kind ==
             semir::TypeKind::Void) {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
  Hooks.addFunction(SourceName, WrapperId);
  return WrapperId;
}

void CImporter::Impl::importCRecord(CXCursor Cursor,
                                    llvm::StringRef NameSpace) {
  CXType Type = clang_getCursorType(Cursor);
  CXString Spelling = clang_getTypeSpelling(Type);
  std::string Key = CRecordNamespace + ":" + clang_getCString(Spelling);
  clang_disposeString(Spelling);
  std::string Name = [&] {
    CXString Value = clang_getCursorSpelling(Cursor);
    std::string Result = clang_getCString(Value);
    clang_disposeString(Value);
    return Result;
  }();
  if (Name.empty())
    return;
  auto Existing = CRecordTypes.find(Key);
  semir::TypeId Named;
  if (Existing == CRecordTypes.end()) {
    std::string QualifiedName = NameSpace.str() + "." + Name;
    semir::NameId Qualified = Module.Names.add(QualifiedName);
    Named = Module.Types.addNamedStruct(Qualified);
    CRecordTypes[Key] = Named;
  } else {
    Named = Existing->second;
  }
  Hooks.addNamedType(NameSpace.str() + "." + Name, Named);
  if (!clang_isCursorDefinition(Cursor)) {
    if (Existing == CRecordTypes.end())
      Module.Types.setStructOpaque(Named, true);
    return;
  }
  if (FilledCRecordTypes.contains(Named.getRawEncoding()))
    return;
  FilledCRecordTypes.insert(Named.getRawEncoding());

  CRecordLayout Layout = buildCRecordLayout(clang_getCursorType(Cursor));
  Module.Types.setStructBody(Named, Layout.Fields, Layout.Packed);
  Module.Types.setStructOpaque(Named, false);
}

void CImporter::Impl::importCEnum(CXCursor Cursor, llvm::StringRef NameSpace) {
  CXType Underlying = clang_getEnumDeclIntegerType(Cursor);
  semir::TypeId Type = Underlying.kind == CXType_Invalid
                           ? Module.Types.addInteger(32)
                           : convertCType(Underlying);
  CXString Spelling = clang_getTypeSpelling(clang_getCursorType(Cursor));
  std::string Key = CRecordNamespace + ":" + clang_getCString(Spelling);
  clang_disposeString(Spelling);
  CRecordTypes[Key] = Type;
  CXString NameValue = clang_getCursorSpelling(Cursor);
  std::string Name = clang_getCString(NameValue);
  clang_disposeString(NameValue);
  if (!Name.empty())
    Hooks.addNamedType(NameSpace.str() + "." + Name, Type);

  struct Context {
    CImporter::Impl *Self;
    llvm::StringRef NameSpace;
    semir::TypeId Type;
  } EnumContext{this, NameSpace, Type};
  auto Visitor = [](CXCursor Constant, CXCursor, CXClientData Data) {
    Context &VisitContext = *static_cast<Context *>(Data);
    if (clang_getCursorKind(Constant) != CXCursor_EnumConstantDecl)
      return CXChildVisit_Continue;
    CXString Spelling = clang_getCursorSpelling(Constant);
    std::string Name = clang_getCString(Spelling);
    clang_disposeString(Spelling);
    if (Name.empty())
      return CXChildVisit_Continue;
    int64_t Value = clang_getEnumConstantDeclValue(Constant);
    unsigned Bits =
        VisitContext.Self->Module.Types.get(VisitContext.Type).Data0;
    semir::ConstantId Id = VisitContext.Self->Module.Constants.addInteger(
        VisitContext.Type,
        llvm::APInt(Bits, static_cast<uint64_t>(Value), true));
    VisitContext.Self->Hooks.addConstant(
        VisitContext.NameSpace.str() + "." + Name, VisitContext.Type, Id);
    return CXChildVisit_Continue;
  };
  clang_visitChildren(Cursor, Visitor, &EnumContext);
}

void CImporter::Impl::importCTypedef(CXCursor Cursor,
                                     llvm::StringRef NameSpace) {
  CXString NameValue = clang_getCursorSpelling(Cursor);
  std::string Name = clang_getCString(NameValue);
  clang_disposeString(NameValue);
  if (Name.empty())
    return;
  CXType Underlying = clang_getTypedefDeclUnderlyingType(Cursor);
  semir::TypeId Type = convertCType(Underlying);
  Hooks.addNamedType(NameSpace.str() + "." + Name, Type);
  CXString Spelling = clang_getTypeSpelling(clang_getCursorType(Cursor));
  CRecordTypes[CRecordNamespace + ":" + clang_getCString(Spelling)] = Type;
  clang_disposeString(Spelling);
}

void CImporter::Impl::importCVar(CXCursor Cursor, llvm::StringRef NameSpace) {
  if (!clang_Cursor_hasVarDeclGlobalStorage(Cursor))
    return;
  CXLinkageKind Linkage = clang_getCursorLinkage(Cursor);
  if (Linkage == CXLinkage_Internal || Linkage == CXLinkage_NoLinkage)
    return;
  CXString NameValue = clang_getCursorSpelling(Cursor);
  std::string Name = clang_getCString(NameValue);
  clang_disposeString(NameValue);
  if (Name.empty())
    return;
  std::string Qualified = NameSpace.str() + "." + Name;
  if (Hooks.hasGlobal(Qualified))
    return;
  CXType Type = clang_getCursorType(Cursor);
  semir::Global Global;
  Global.Name = Module.Names.add(Name);
  Global.Type = convertCType(Type);
  Global.Link = semir::Linkage::External;
  Global.IsDeclaration = true;
  Global.IsConstant = clang_isConstQualifiedType(Type) != 0;
  semir::GlobalId Id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(Global);
  Hooks.addGlobal(Qualified, Id);
}

void CImporter::Impl::importCMacro(CXTranslationUnit Unit, CXCursor Cursor,
                                   llvm::StringRef NameSpace) {
  CXString NameValue = clang_getCursorSpelling(Cursor);
  std::string Name = clang_getCString(NameValue);
  clang_disposeString(NameValue);
  if (Name.empty())
    return;
  std::string Qualified = NameSpace.str() + "." + Name;
  if (clang_Cursor_isMacroFunctionLike(Cursor)) {
    SkippedMacros.insert(Qualified);
    return;
  }
  if (Hooks.hasConstant(Qualified))
    return;
  CXSourceRange Range = clang_getCursorExtent(Cursor);
  CXToken *Tokens = nullptr;
  unsigned Count = 0;
  clang_tokenize(Unit, Range, &Tokens, &Count);
  if (!Tokens || Count < 2) {
    if (Tokens)
      clang_disposeTokens(Unit, Tokens, Count);
    SkippedMacros.insert(Qualified);
    if (!llvm::StringRef(Name).starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {Qualified});
    return;
  }
  llvm::SmallVector<std::string, 8> Spellings;
  for (unsigned I = 1; I < Count; ++I) {
    CXString Spelling = clang_getTokenSpelling(Unit, Tokens[I]);
    Spellings.push_back(clang_getCString(Spelling));
    clang_disposeString(Spelling);
  }
  clang_disposeTokens(Unit, Tokens, Count);

  if (Spellings.size() == 1 &&
      llvm::StringRef(Spellings[0]).starts_with("\"")) {
    std::string Bytes = decodeCStringLiteral(Spellings[0]);
    Bytes.push_back('\0');
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Type = Module.Types.addArray(Byte, Bytes.size());
    semir::ConstantId Value = Module.Constants.addString(Type, Bytes);
    Hooks.addConstant(Qualified, Type, Value);
    return;
  }

  size_t Position = 0;
  std::function<std::optional<int64_t>()> ParseExpression;
  std::function<std::optional<int64_t>()> ParsePrimary;
  std::function<std::optional<int64_t>()> ParseUnary;
  ParsePrimary = [&]() -> std::optional<int64_t> {
    if (Position >= Spellings.size())
      return std::nullopt;
    const std::string &Text = Spellings[Position];
    if (Text == "(") {
      ++Position;
      auto Value = ParseExpression();
      if (!Value || Position >= Spellings.size() || Spellings[Position] != ")")
        return std::nullopt;
      ++Position;
      return Value;
    }
    if (llvm::StringRef(Text).starts_with("'") &&
        llvm::StringRef(Text).ends_with("'")) {
      ++Position;
      std::string Decoded = decodeCStringLiteral(Text);
      if (Decoded.empty())
        return std::nullopt;
      return static_cast<int64_t>(static_cast<unsigned char>(Decoded.front()));
    }
    bool IdentifierStart = (Text[0] >= 'a' && Text[0] <= 'z') ||
                           (Text[0] >= 'A' && Text[0] <= 'Z') || Text[0] == '_';
    if (IdentifierStart) {
      auto It = CMacroIntegers.find(Text);
      if (It == CMacroIntegers.end())
        return std::nullopt;
      ++Position;
      return It->second;
    }
    std::string Number = Text;
    while (!Number.empty() && (Number.back() == 'u' || Number.back() == 'U' ||
                               Number.back() == 'l' || Number.back() == 'L'))
      Number.pop_back();
    uint64_t Value = 0;
    if (Number.empty() || llvm::StringRef(Number).getAsInteger(0, Value))
      return std::nullopt;
    ++Position;
    return static_cast<int64_t>(Value);
  };
  ParseUnary = [&]() -> std::optional<int64_t> {
    if (Position < Spellings.size()) {
      const std::string &Text = Spellings[Position];
      if (Text == "-" || Text == "+" || Text == "~" || Text == "!") {
        ++Position;
        auto Value = ParseUnary();
        if (!Value)
          return std::nullopt;
        if (Text == "-")
          return -*Value;
        if (Text == "+")
          return *Value;
        if (Text == "~")
          return ~*Value;
        return *Value == 0 ? 1 : 0;
      }
    }
    return ParsePrimary();
  };
  std::function<std::optional<int64_t>(int)> Binary;
  Binary = [&](int MinPrecedence) -> std::optional<int64_t> {
    auto Lhs = ParseUnary();
    if (!Lhs)
      return std::nullopt;
    while (Position < Spellings.size()) {
      const std::string &Op = Spellings[Position];
      int Precedence = 0;
      if (Op == "*" || Op == "/" || Op == "%")
        Precedence = 5;
      else if (Op == "+" || Op == "-")
        Precedence = 4;
      else if (Op == "<<" || Op == ">>")
        Precedence = 3;
      else if (Op == "&")
        Precedence = 2;
      else if (Op == "^")
        Precedence = 1;
      else if (Op == "|")
        Precedence = 0;
      else
        break;
      if (Precedence < MinPrecedence)
        break;
      ++Position;
      auto Rhs = Binary(Precedence + 1);
      if (!Rhs)
        return std::nullopt;
      if (Op == "*")
        *Lhs *= *Rhs;
      else if (Op == "/") {
        if (*Rhs == 0)
          return std::nullopt;
        *Lhs /= *Rhs;
      } else if (Op == "%") {
        if (*Rhs == 0)
          return std::nullopt;
        *Lhs %= *Rhs;
      } else if (Op == "+")
        *Lhs += *Rhs;
      else if (Op == "-")
        *Lhs -= *Rhs;
      else if (Op == "<<")
        *Lhs <<= *Rhs;
      else if (Op == ">>")
        *Lhs >>= *Rhs;
      else if (Op == "&")
        *Lhs &= *Rhs;
      else if (Op == "^")
        *Lhs ^= *Rhs;
      else if (Op == "|")
        *Lhs |= *Rhs;
    }
    return Lhs;
  };
  ParseExpression = [&]() -> std::optional<int64_t> { return Binary(0); };
  auto Value = ParseExpression();
  if (!Value || Position != Spellings.size()) {
    SkippedMacros.insert(Qualified);
    if (!llvm::StringRef(Name).starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {Qualified});
    return;
  }
  CMacroIntegers[Name] = *Value;
  semir::TypeId Type = Module.Types.addInteger(
      *Value >= -2147483648LL && *Value <= 2147483647LL ? 32 : 64);
  semir::ConstantId Id = Module.Constants.addInteger(
      Type, llvm::APInt(Module.Types.get(Type).Data0,
                        static_cast<uint64_t>(*Value), true));
  Hooks.addConstant(Qualified, Type, Id);
}

void CImporter::Impl::importCDeclarations(CXTranslationUnit Unit,
                                          llvm::StringRef NameSpace,
                                          llvm::StringRef HeaderPath) {
  struct Context {
    CImporter::Impl *Self;
    CXTranslationUnit Unit;
    llvm::StringRef NameSpace;
    llvm::StringRef Header;
  } TranslationState{this, Unit, NameSpace, HeaderPath};
  auto Visitor = [](CXCursor Cursor, CXCursor, CXClientData Data) {
    Context &VisitContext = *static_cast<Context *>(Data);
    switch (clang_getCursorKind(Cursor)) {
    case CXCursor_StructDecl:
    case CXCursor_UnionDecl:
      VisitContext.Self->importCRecord(Cursor, VisitContext.NameSpace);
      break;
    case CXCursor_EnumDecl:
      VisitContext.Self->importCEnum(Cursor, VisitContext.NameSpace);
      break;
    case CXCursor_TypedefDecl:
      VisitContext.Self->importCTypedef(Cursor, VisitContext.NameSpace);
      break;
    case CXCursor_VarDecl:
      VisitContext.Self->importCVar(Cursor, VisitContext.NameSpace);
      break;
    case CXCursor_MacroDefinition:
      VisitContext.Self->importCMacro(VisitContext.Unit, Cursor,
                                      VisitContext.NameSpace);
      break;
    default:
      break;
    }
    return CXChildVisit_Continue;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(Unit), Visitor,
                      &TranslationState);
}

void CImporter::Impl::importCHeaders(llvm::ArrayRef<std::string> Headers,
                                     llvm::StringRef NameSpace) {
  if (Headers.empty())
    return;
  auto ResolveHeader = [&](llvm::StringRef Header) {
    llvm::SmallString<256> HeaderPath(Header);
    if (llvm::sys::path::is_absolute(HeaderPath))
      return llvm::SmallString<256>(HeaderPath);
    llvm::SmallVector<llvm::StringRef, 16> Directories;
    Directories.push_back(Options.SourceDirectory);
    for (const std::string &Path : Options.IncludePaths)
      Directories.push_back(Path);
    for (const std::string &Path : Options.SystemIncludePaths)
      Directories.push_back(Path);
    Directories.push_back("/usr/local/include");
    Directories.push_back("/usr/include/x86_64-linux-gnu");
    Directories.push_back("/usr/include");
    for (llvm::StringRef Directory : Directories) {
      if (Directory.empty())
        continue;
      llvm::SmallString<256> Candidate(Directory);
      llvm::sys::path::append(Candidate, Header);
      if (llvm::sys::fs::exists(Candidate))
        return llvm::SmallString<256>(Candidate);
    }
    return llvm::SmallString<256>(Header);
  };
  llvm::SmallVector<llvm::SmallString<256>, 0> Resolved;
  for (const std::string &Header : Headers)
    Resolved.push_back(ResolveHeader(Header));
  llvm::SmallString<256> HeaderPath =
      Resolved.size() == 1 ? Resolved.front() : Resolved.front();
  std::string HeaderText = Headers.front();
  for (size_t I = 1; I != Headers.size(); ++I)
    HeaderText += ", " + Headers[I];

  CXIndex Index = clang_createIndex(0, 0);
  llvm::SmallVector<std::string, 8> ArgumentStorage;
  ArgumentStorage.push_back("-x");
  ArgumentStorage.push_back("c-header");
  std::string TargetTriple = Options.TargetTriple;
  if (TargetTriple.empty())
    TargetTriple = llvm::sys::getDefaultTargetTriple();
  ArgumentStorage.push_back("-target");
  ArgumentStorage.push_back(TargetTriple);
  for (const std::string &Path : Options.IncludePaths)
    ArgumentStorage.push_back("-I" + Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    ArgumentStorage.push_back("-isystem" + Path);
  ArgumentStorage.push_back("-isystem/usr/local/include");
  ArgumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  ArgumentStorage.push_back("-isystem/usr/include");
  for (const std::string &Define : Options.Defines)
    ArgumentStorage.push_back("-D" + Define);
  if (!Options.Standard.empty())
    ArgumentStorage.push_back("-std=" + Options.Standard);
  llvm::SmallVector<const char *, 16> Arguments;
  for (const std::string &Argument : ArgumentStorage)
    Arguments.push_back(Argument.c_str());

  uint64_t CacheKey = 1469598103934665603ull;
  auto Mix = [&](llvm::StringRef Value) {
    CacheKey ^= Value.size();
    CacheKey *= 1099511628211ull;
    for (char C : Value) {
      CacheKey ^= static_cast<unsigned char>(C);
      CacheKey *= 1099511628211ull;
    }
  };
  Mix("pllvm.importC.v2");
  Mix(pllvm::version());
  {
    CXString Version = clang_getClangVersion();
    Mix(clang_getCString(Version));
    clang_disposeString(Version);
  }
  Mix(std::to_string(Resolved.size()));
  for (const llvm::SmallString<256> &Path : Resolved) {
    Mix(Path);
    auto HeaderBuffer = llvm::MemoryBuffer::getFile(Path);
    if (HeaderBuffer)
      Mix((*HeaderBuffer)->getBuffer());
  }
  for (const std::string &Argument : ArgumentStorage)
    Mix(Argument);

  llvm::SmallString<256> CachePath;
  llvm::SmallString<256> UmbrellaPath;
  bool RemoveUmbrella = false;
  std::string UmbrellaSource;
  llvm::SmallString<256> ParsePath = HeaderPath;
  if (Resolved.size() > 1) {
    UmbrellaSource = "";
    for (const llvm::SmallString<256> &Path : Resolved) {
      UmbrellaSource += "#include \"";
      llvm::SmallString<256> Slashed(Path);
      llvm::sys::path::native(Slashed, llvm::sys::path::Style::posix);
      UmbrellaSource += Slashed.str().str();
      UmbrellaSource += "\"\n";
    }
  }
  if (!Options.CacheDir.empty()) {
    CachePath = Options.CacheDir;
    llvm::sys::path::append(CachePath, "importC");
    llvm::sys::fs::create_directories(CachePath);
    llvm::sys::path::append(CachePath, llvm::utohexstr(CacheKey) + ".pch");
    if (!UmbrellaSource.empty()) {
      UmbrellaPath = CachePath;
      llvm::sys::path::replace_extension(UmbrellaPath, ".h");
      std::error_code Ec;
      llvm::raw_fd_ostream Stream(UmbrellaPath, Ec, llvm::sys::fs::OF_None);
      if (!Ec)
        Stream << UmbrellaSource;
      else
        llvm::consumeError(llvm::errorCodeToError(Ec));
      ParsePath = UmbrellaPath;
    }
  } else if (!UmbrellaSource.empty()) {
    int Fd = -1;
    if (!llvm::sys::fs::createTemporaryFile("pllvm-importc", "h", Fd,
                                            UmbrellaPath)) {
      llvm::raw_fd_ostream Stream(Fd, true);
      Stream << UmbrellaSource;
      RemoveUmbrella = true;
      ParsePath = UmbrellaPath;
    }
  }

  llvm::SmallString<256> DependencyPath(CachePath);
  DependencyPath += ".deps";

  struct HeaderDependency {
    std::string Path;
    uint64_t Hash = 0;
  };
  auto CollectDependencies = [](CXTranslationUnit Unit) {
    llvm::SmallVector<HeaderDependency, 16> Dependencies;
    auto Visitor = [](CXFile File, CXSourceLocation *, unsigned,
                      CXClientData Data) {
      auto *Dependencies =
          static_cast<llvm::SmallVectorImpl<HeaderDependency> *>(Data);
      CXString Name = clang_getFileName(File);
      llvm::StringRef Path = clang_getCString(Name);
      if (!Path.empty()) {
        std::string Owned = Path.str();
        if (auto Buffer = llvm::MemoryBuffer::getFile(Owned))
          Dependencies->push_back(
              {Owned, hashHeaderContents((*Buffer)->getBuffer())});
      }
      clang_disposeString(Name);
    };
    clang_getInclusions(Unit, Visitor, &Dependencies);
    llvm::sort(Dependencies,
               [](const HeaderDependency &A, const HeaderDependency &B) {
                 return A.Path < B.Path;
               });
    Dependencies.erase(
        llvm::unique(Dependencies,
                     [](const HeaderDependency &A, const HeaderDependency &B) {
                       return A.Path == B.Path;
                     }),
        Dependencies.end());
    return Dependencies;
  };
  auto DependenciesMatch = [&]() {
    auto Buffer = llvm::MemoryBuffer::getFile(DependencyPath);
    if (!Buffer)
      return false;
    llvm::SmallVector<llvm::StringRef, 32> Lines;
    (*Buffer)->getBuffer().split(Lines, '\n');
    if (Lines.empty() || Lines.front() != "pllvm.importC.deps.v1")
      return false;
    for (llvm::StringRef Line : llvm::ArrayRef(Lines).drop_front()) {
      Line = Line.rtrim();
      if (Line.empty())
        continue;
      auto Separator = Line.find('\t');
      if (Separator == llvm::StringRef::npos)
        return false;
      uint64_t Expected = 0;
      if (Line.take_front(Separator).getAsInteger(16, Expected))
        return false;
      auto File = llvm::MemoryBuffer::getFile(Line.drop_front(Separator + 1));
      if (!File || hashHeaderContents((*File)->getBuffer()) != Expected)
        return false;
    }
    return true;
  };

  CXTranslationUnit Unit = nullptr;
  bool CacheHit = false;
  if (!CachePath.empty() && llvm::sys::fs::exists(CachePath) &&
      llvm::sys::fs::exists(DependencyPath)) {
    Unit = clang_createTranslationUnit(Index, CachePath.c_str());
    if (Unit && !DependenciesMatch()) {
      clang_disposeTranslationUnit(Unit);
      Unit = nullptr;
    }
    if (Unit) {
      CacheHit = true;
      if (Options.Verbose)
        llvm::errs() << "pllvm: importC cache hit for '" << HeaderText << "'\n";
    }
  }
  if (!Unit) {
    Unit = clang_parseTranslationUnit(
        Index, ParsePath.c_str(), Arguments.data(),
        static_cast<int>(Arguments.size()), nullptr, 0,
        CXTranslationUnit_DetailedPreprocessingRecord);
    if (Options.Verbose && !CachePath.empty())
      llvm::errs() << "pllvm: importC cache miss for '" << HeaderText << "'\n";
  }
  if (!Unit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot parse C header '" + HeaderText + "'"});
    clang_disposeIndex(Index);
    return;
  }

  CRecordNamespace = NameSpace.str();
  importCDeclarations(Unit, NameSpace, HeaderText);

  struct ImportContext {
    CImporter::Impl *Self;
    llvm::StringRef NameSpace;
  } ImportState{this, NameSpace};

  auto Visitor = [](CXCursor Cursor, CXCursor, CXClientData Data) {
    ImportContext &VisitContext = *static_cast<ImportContext *>(Data);
    if (clang_getCursorKind(Cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXLinkageKind Linkage = clang_getCursorLinkage(Cursor);
    if (Linkage == CXLinkage_Internal || Linkage == CXLinkage_NoLinkage)
      return CXChildVisit_Continue;
    CXString Name = clang_getCursorSpelling(Cursor);
    std::string FunctionName = clang_getCString(Name);
    clang_disposeString(Name);
    if (FunctionName.empty())
      return CXChildVisit_Continue;

    CXType FunctionType = clang_getCursorType(Cursor);
    int ArgumentCount = clang_getNumArgTypes(FunctionType);
    bool VarArg = clang_isFunctionTypeVariadic(FunctionType) != 0;
    CAbiInfo ReturnAbi = VisitContext.Self->classifyCAggregate(
        clang_getResultType(FunctionType), true);
    llvm::SmallVector<CAbiInfo, 0> ParameterAbi;
    llvm::SmallVector<semir::TypeId, 0> LogicalParams;
    bool Aggregate = ReturnAbi.Aggregate;
    bool Supported = ReturnAbi.Supported;
    for (int I = 0; I < ArgumentCount; ++I) {
      CAbiInfo Info = VisitContext.Self->classifyCAggregate(
          clang_getArgType(FunctionType, I), false);
      Aggregate |= Info.Aggregate;
      Supported &= Info.Supported;
      LogicalParams.push_back(Info.LogicalType);
      ParameterAbi.push_back(Info);
    }
    if (!Supported || (Aggregate && VarArg)) {
      VisitContext.Self->Diagnostics.report(
          DiagnosticID::warn_unused, SourceLocation(),
          {"skipping C function '" + FunctionName +
           "': unsupported or variadic aggregate ABI"});
      return CXChildVisit_Continue;
    }
    std::string SourceName = FunctionName;
    std::string QualifiedName =
        VisitContext.NameSpace.empty()
            ? SourceName
            : (VisitContext.NameSpace + "." + SourceName).str();
    if (VisitContext.Self->Hooks.hasFunction(QualifiedName))
      return CXChildVisit_Continue;

    llvm::SmallVector<semir::TypeId, 0> AbiParams;
    if (ReturnAbi.SRet)
      AbiParams.push_back(VisitContext.Self->Module.Types.addPointer(0));
    for (const CAbiInfo &Info : ParameterAbi) {
      if (!Info.Aggregate)
        AbiParams.push_back(Info.LogicalType);
      else if (Info.ByVal)
        AbiParams.push_back(VisitContext.Self->Module.Types.addPointer(0));
      else
        for (const CAbiPart &Part : Info.ParamParts)
          AbiParams.push_back(Part.Type);
    }
    semir::TypeId AbiReturn =
        ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType;
    semir::TypeId RealType = VisitContext.Self->Module.Types.addFunction(
        AbiReturn, AbiParams, VarArg);

    semir::Function Real;
    Real.Name = VisitContext.Self->Module.Names.add(FunctionName);
    Real.Type = RealType;
    Real.IsDeclaration = true;
    Real.IsExternal = true;
    semir::FunctionId RealId(
        static_cast<uint32_t>(VisitContext.Self->Module.Functions.size()));
    VisitContext.Self->Module.Functions.push_back(Real);
    semir::Function &StoredReal =
        VisitContext.Self->Module.Functions[RealId.getRawEncoding()];
    StoredReal.ParamAttributes.resize(AbiParams.size());
    size_t AbiIndex = 0;
    auto AddAttr = [&](size_t Index, semir::Attribute Attribute) {
      if (Index < StoredReal.ParamAttributes.size())
        StoredReal.ParamAttributes[Index].push_back(
            VisitContext.Self->Module.Attributes.add(Attribute));
    };
    if (ReturnAbi.SRet) {
      semir::Attribute Sret;
      Sret.Kind = semir::AttributeKind::Type;
      Sret.Name = VisitContext.Self->Module.Names.add("sret");
      Sret.Type = ReturnAbi.LogicalType;
      AddAttr(AbiIndex, Sret);
      semir::Attribute Align;
      Align.Kind = semir::AttributeKind::Integer;
      Align.Name = VisitContext.Self->Module.Names.add("align");
      Align.Value = ReturnAbi.Align;
      AddAttr(AbiIndex, Align);
      ++AbiIndex;
    }
    for (size_t I = 0; I != ParameterAbi.size(); ++I) {
      const CAbiInfo &Info = ParameterAbi[I];
      if (Info.Aggregate && Info.ByVal) {
        semir::Attribute Byval;
        Byval.Kind = semir::AttributeKind::Type;
        Byval.Name = VisitContext.Self->Module.Names.add("byval");
        Byval.Type = Info.LogicalType;
        AddAttr(AbiIndex, Byval);
        semir::Attribute Align;
        Align.Kind = semir::AttributeKind::Integer;
        Align.Name = VisitContext.Self->Module.Names.add("align");
        Align.Value = Info.Align;
        AddAttr(AbiIndex, Align);
      }
      if (Info.AlignStack) {
        semir::Attribute AlignStack;
        AlignStack.Kind = semir::AttributeKind::Integer;
        AlignStack.Name = VisitContext.Self->Module.Names.add("alignstack");
        AlignStack.Value = 8;
        AddAttr(AbiIndex, AlignStack);
      }
      if (Info.Aggregate && !Info.ByVal)
        AbiIndex += Info.ParamParts.size();
      else
        ++AbiIndex;
    }

    if (!ReturnAbi.Aggregate) {
      semir::AttributeId Extension =
          VisitContext.Self->makeCImportExtensionAttribute(
              clang_getResultType(FunctionType), false);
      if (Extension.isValid())
        StoredReal.ReturnAttributes.push_back(Extension);
    }
    size_t ExtensionIndex = ReturnAbi.SRet ? 1 : 0;
    for (int I = 0; I != ArgumentCount; ++I) {
      const CAbiInfo &Info = ParameterAbi[I];
      if (!Info.Aggregate) {
        semir::AttributeId Extension =
            VisitContext.Self->makeCImportExtensionAttribute(
                clang_getArgType(FunctionType, I), true);
        if (Extension.isValid() &&
            ExtensionIndex < StoredReal.ParamAttributes.size())
          StoredReal.ParamAttributes[ExtensionIndex].push_back(Extension);
        ++ExtensionIndex;
      } else if (Info.ByVal) {
        ++ExtensionIndex;
      } else {
        ExtensionIndex += Info.ParamParts.size();
      }
    }
    VisitContext.Self->Hooks.applyFunctionDefaults(StoredReal);
    semir::FunctionId Exposed = RealId;
    if (Aggregate)
      Exposed = VisitContext.Self->createCAbiWrapper(
          RealId, RealType, LogicalParams, ParameterAbi, ReturnAbi, SourceName);
    else if (!VisitContext.Self->Hooks.hasFunction(SourceName))
      VisitContext.Self->Hooks.addFunction(SourceName, RealId);
    if (!VisitContext.NameSpace.empty())
      VisitContext.Self->Hooks.addFunction(QualifiedName, Exposed);
    return CXChildVisit_Continue;
  };

  clang_visitChildren(clang_getTranslationUnitCursor(Unit), Visitor,
                      &ImportState);
  CRecordNamespace.clear();
  bool HadError = false;
  unsigned DiagnosticCount = clang_getNumDiagnostics(Unit);
  for (unsigned I = 0; I < DiagnosticCount; ++I) {
    CXDiagnostic Diagnostic = clang_getDiagnostic(Unit, I);
    if (clang_getDiagnosticSeverity(Diagnostic) >= CXDiagnostic_Error) {
      HadError = true;
      CXString Message = clang_getDiagnosticSpelling(Diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C header: ") + clang_getCString(Message)});
      clang_disposeString(Message);
    }
    clang_disposeDiagnostic(Diagnostic);
  }
  if (!CacheHit && !HadError && !CachePath.empty()) {
    int Saved = clang_saveTranslationUnit(Unit, CachePath.c_str(),
                                          clang_defaultSaveOptions(Unit));
    if (Saved != CXError_Success && Options.Verbose)
      llvm::errs() << "pllvm: cannot write importC cache for '" << HeaderText
                   << "'\n";
    if (Saved == CXError_Success) {
      std::error_code Error;
      llvm::raw_fd_ostream Stream(DependencyPath, Error);
      if (!Error) {
        Stream << "pllvm.importC.deps.v1\n";
        for (const HeaderDependency &Dependency : CollectDependencies(Unit))
          Stream << llvm::utohexstr(Dependency.Hash) << '\t' << Dependency.Path
                 << '\n';
      }
    }
  }
  clang_disposeTranslationUnit(Unit);
  clang_disposeIndex(Index);
  if (RemoveUmbrella)
    llvm::sys::fs::remove(UmbrellaPath);
}

uint64_t CImporter::headerSetFingerprint(const CImportOptions &Options,
                                         llvm::ArrayRef<std::string> Headers) {
  if (Headers.empty())
    return 0;
  auto ResolveHeader = [&](llvm::StringRef Header) {
    llvm::SmallString<256> HeaderPath(Header);
    if (llvm::sys::path::is_absolute(HeaderPath))
      return llvm::SmallString<256>(HeaderPath);
    llvm::SmallVector<llvm::StringRef, 16> Directories;
    Directories.push_back(Options.SourceDirectory);
    for (const std::string &Path : Options.IncludePaths)
      Directories.push_back(Path);
    for (const std::string &Path : Options.SystemIncludePaths)
      Directories.push_back(Path);
    Directories.push_back("/usr/local/include");
    Directories.push_back("/usr/include/x86_64-linux-gnu");
    Directories.push_back("/usr/include");
    for (llvm::StringRef Directory : Directories) {
      if (Directory.empty())
        continue;
      llvm::SmallString<256> Candidate(Directory);
      llvm::sys::path::append(Candidate, Header);
      if (llvm::sys::fs::exists(Candidate))
        return llvm::SmallString<256>(Candidate);
    }
    return llvm::SmallString<256>(Header);
  };
  llvm::SmallVector<llvm::SmallString<256>, 0> Resolved;
  for (const std::string &Header : Headers)
    Resolved.push_back(ResolveHeader(Header));

  llvm::SmallVector<std::string, 8> ArgumentStorage;
  ArgumentStorage.push_back("-x");
  ArgumentStorage.push_back("c-header");
  std::string TargetTriple = Options.TargetTriple;
  if (TargetTriple.empty())
    TargetTriple = llvm::sys::getDefaultTargetTriple();
  ArgumentStorage.push_back("-target");
  ArgumentStorage.push_back(TargetTriple);
  for (const std::string &Path : Options.IncludePaths)
    ArgumentStorage.push_back("-I" + Path);
  for (const std::string &Path : Options.SystemIncludePaths)
    ArgumentStorage.push_back("-isystem" + Path);
  ArgumentStorage.push_back("-isystem/usr/local/include");
  ArgumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  ArgumentStorage.push_back("-isystem/usr/include");
  for (const std::string &Define : Options.Defines)
    ArgumentStorage.push_back("-D" + Define);
  if (!Options.Standard.empty())
    ArgumentStorage.push_back("-std=" + Options.Standard);
  llvm::SmallVector<const char *, 16> Arguments;
  for (const std::string &Argument : ArgumentStorage)
    Arguments.push_back(Argument.c_str());

  llvm::SmallString<256> UmbrellaPath;
  bool RemoveUmbrella = false;
  std::string UmbrellaSource;
  for (const llvm::SmallString<256> &Path : Resolved) {
    UmbrellaSource += "#include \"";
    llvm::SmallString<256> Slashed(Path);
    llvm::sys::path::native(Slashed, llvm::sys::path::Style::posix);
    UmbrellaSource += Slashed.str().str();
    UmbrellaSource += "\"\n";
  }
  int Fd = -1;
  if (llvm::sys::fs::createTemporaryFile("pllvm-importc-fp", "h", Fd,
                                         UmbrellaPath))
    return 0;
  {
    llvm::raw_fd_ostream Stream(Fd, true);
    Stream << UmbrellaSource;
  }
  RemoveUmbrella = true;
  CXIndex Index = clang_createIndex(0, 0);
  CXTranslationUnit Unit =
      clang_parseTranslationUnit(Index, UmbrellaPath.c_str(), Arguments.data(),
                                 static_cast<int>(Arguments.size()), nullptr, 0,
                                 CXTranslationUnit_DetailedPreprocessingRecord);
  if (!Unit) {
    clang_disposeIndex(Index);
    llvm::sys::fs::remove(UmbrellaPath);
    return 0;
  }
  uint64_t Hash = 1469598103934665603ull;
  auto Mix = [&](llvm::StringRef Value) {
    Hash ^= Value.size();
    Hash *= 1099511628211ull;
    for (char C : Value) {
      Hash ^= static_cast<unsigned char>(C);
      Hash *= 1099511628211ull;
    }
  };
  struct Dependency {
    std::string Path;
    uint64_t Hash;
  };
  llvm::SmallVector<Dependency, 32> Dependencies;
  auto Visitor = [](CXFile File, CXSourceLocation *, unsigned,
                    CXClientData Data) {
    auto &Dependencies =
        *static_cast<llvm::SmallVectorImpl<Dependency> *>(Data);
    CXString Name = clang_getFileName(File);
    llvm::StringRef Path = clang_getCString(Name);
    if (!Path.empty()) {
      std::string Owned = Path.str();
      if (auto Buffer = llvm::MemoryBuffer::getFile(Owned))
        Dependencies.push_back(
            {Owned, hashHeaderContents((*Buffer)->getBuffer())});
    }
    clang_disposeString(Name);
  };
  clang_getInclusions(Unit, Visitor, &Dependencies);
  llvm::sort(Dependencies, [](const Dependency &A, const Dependency &B) {
    return A.Path < B.Path;
  });
  Dependencies.erase(llvm::unique(Dependencies,
                                  [](const Dependency &A, const Dependency &B) {
                                    return A.Path == B.Path;
                                  }),
                     Dependencies.end());
  for (const Dependency &Dependency : Dependencies) {
    Mix(Dependency.Path);
    Mix(llvm::utohexstr(Dependency.Hash));
  }
  Mix(pllvm::version());
  CXString ClangVersion = clang_getClangVersion();
  Mix(clang_getCString(ClangVersion));
  clang_disposeString(ClangVersion);
  for (const std::string &Argument : ArgumentStorage)
    Mix(Argument);
  clang_disposeTranslationUnit(Unit);
  clang_disposeIndex(Index);
  if (RemoveUmbrella)
    llvm::sys::fs::remove(UmbrellaPath);
  return Hash;
}

CImporter::CImporter(semir::Module &Module, CImportOptions Options,
                     CImportHooks &Hooks, DiagnosticEngine &Diagnostics)
    : Implementation(std::make_unique<Impl>(Module, std::move(Options), Hooks,
                                            Diagnostics)) {}

CImporter::~CImporter() = default;

bool CImporter::isSkippedMacro(llvm::StringRef QualifiedName) const {
  return Implementation->SkippedMacros.contains(QualifiedName);
}

void CImporter::importHeader(llvm::StringRef Header,
                             llvm::StringRef NameSpace) {
  std::string Owned = Header.str();
  Implementation->importCHeaders(Owned, NameSpace);
}

void CImporter::importHeaders(llvm::ArrayRef<std::string> Headers,
                              llvm::StringRef NameSpace) {
  Implementation->importCHeaders(Headers, NameSpace);
}

bool CImporter::isCAbiAggregate(semir::TypeId Type) const {
  return Implementation->isCAbiAggregate(Type);
}

bool CImporter::classifyCAbiSignature(
    semir::TypeId ReturnType, llvm::ArrayRef<semir::TypeId> Params,
    CAbiInfo &ReturnAbi, llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  return Implementation->classifyCAbiSignature(ReturnType, Params, ReturnAbi,
                                               ParameterAbi);
}

void CImporter::createCExportWrapper(semir::FunctionId SourceFunction,
                                     llvm::ArrayRef<CAbiInfo> ParameterAbi,
                                     CAbiInfo ReturnAbi) {
  Implementation->createCExportWrapper(SourceFunction, ParameterAbi, ReturnAbi);
}

semir::AttributeId CImporter::makeCAbiExtensionAttribute(semir::TypeId Type) {
  return Implementation->makeCAbiExtensionAttribute(Type);
}

void CImporter::addTargetExtensionAttributes(semir::Function &Function) {
  Implementation->addTargetExtensionAttributes(Function);
}

} // namespace pllvm::codegen
