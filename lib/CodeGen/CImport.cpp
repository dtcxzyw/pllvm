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

namespace {

uint64_t hashHeaderContents(llvm::StringRef contents) {
  uint64_t hash = 1469598103934665603ull;
  hash ^= contents.size();
  hash *= 1099511628211ull;
  for (char c : contents) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string decodeCStringLiteral(llvm::StringRef text) {
  if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                           (text.front() == '\'' && text.back() == '\'')))
    text = text.slice(1, text.size() - 1);
  std::string result;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c != '\\' || i + 1 >= text.size()) {
      result.push_back(c);
      continue;
    }
    char escape = text[++i];
    switch (escape) {
    case 'n':
      result.push_back('\n');
      break;
    case 'r':
      result.push_back('\r');
      break;
    case 't':
      result.push_back('\t');
      break;
    case '0':
      result.push_back('\0');
      break;
    case '\\':
    case '"':
    case '\'':
      result.push_back(escape);
      break;
    case 'x': {
      unsigned value = 0;
      size_t digits = 0;
      while (i + 1 < text.size() && digits != 2 &&
             llvm::isHexDigit(text[i + 1])) {
        int digit = llvm::hexDigitValue(text[++i]);
        value = value * 16 + static_cast<unsigned>(digit);
        ++digits;
      }
      result.push_back(static_cast<char>(value));
      break;
    }
    default:
      result.push_back(escape);
      break;
    }
  }
  return result;
}

} // namespace

struct CImporter::Impl {
  Impl(semir::Module &module, CImportOptions options, CImportHooks &hooks,
       DiagnosticEngine &diagnostics)
      : Module(module), Options(std::move(options)), Hooks(hooks),
        Diagnostics(diagnostics) {
    std::string triple = Options.TargetTriple;
    if (triple.empty())
      triple = llvm::sys::getDefaultTargetTriple();
    PointerWidth = llvm::Triple(triple).isArch64Bit() ? 64 : 32;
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

  uint64_t getTypeSize(semir::TypeId type) const {
    return semir::getTypeSize(Module, type, PointerWidth);
  }

  semir::TypeId convertCType(CXType type);
  enum class CAbiClass : uint8_t { None, Integer, SSE, Memory };
  struct CAbiClassInfo {
    llvm::SmallVector<CAbiClass, 2> Classes;
    llvm::SmallVector<unsigned, 2> FloatCounts;
    llvm::SmallVector<unsigned, 2> DoubleCounts;
    llvm::SmallVector<uint64_t, 2> Coverage;
    bool Unsupported = false;
  };
  void classifyCAbi(CXType type, uint64_t offset, CAbiClassInfo &info);
  CAbiTarget cAbiTarget() const;
  struct CAbiLeaf {
    CXType Type;
    uint64_t Offset = 0;
    uint64_t Size = 0;
  };
  bool collectCAbiLeaves(CXType type, uint64_t offset,
                         llvm::SmallVectorImpl<CAbiLeaf> &leaves,
                         unsigned depth = 0);
  CAbiInfo classifyCAggregate(CXType type, bool isReturn,
                              semir::TypeId logical = semir::TypeId());
  bool isCAbiAggregate(semir::TypeId type) const;
  bool buildCAbiSource(semir::TypeId returnType,
                       llvm::ArrayRef<semir::TypeId> params,
                       std::string &source, std::string &error);
  bool classifyCAbiSignature(semir::TypeId returnType,
                             llvm::ArrayRef<semir::TypeId> params,
                             CAbiInfo &returnAbi,
                             llvm::SmallVectorImpl<CAbiInfo> &parameterAbi);
  semir::AttributeId makeCAbiExtensionAttribute(semir::TypeId type);
  semir::AttributeId makeCImportExtensionAttribute(CXType type, bool parameter);
  void addTargetExtensionAttributes(semir::Function &function);
  void createCExportWrapper(semir::FunctionId sourceId,
                            llvm::ArrayRef<CAbiInfo> parameterAbi,
                            CAbiInfo returnAbi);
  semir::FunctionId
  createCAbiWrapper(semir::FunctionId realFunction, semir::TypeId realType,
                    llvm::ArrayRef<semir::TypeId> logicalParams,
                    llvm::ArrayRef<CAbiInfo> parameterAbi, CAbiInfo returnAbi,
                    llvm::StringRef sourceName);
  struct CRecordLayout {
    llvm::SmallVector<semir::TypeId, 0> Fields;
    bool Packed = false;
  };
  void makeStorageFields(uint64_t size, uint64_t align,
                         llvm::SmallVectorImpl<semir::TypeId> &fields);
  CRecordLayout buildCRecordLayout(CXType type);
  void importCRecord(CXCursor cursor, llvm::StringRef nameSpace);
  void importCEnum(CXCursor cursor, llvm::StringRef nameSpace);
  void importCTypedef(CXCursor cursor, llvm::StringRef nameSpace);
  void importCVar(CXCursor cursor, llvm::StringRef nameSpace);
  void importCMacro(CXTranslationUnit unit, CXCursor cursor,
                    llvm::StringRef nameSpace);
  void importCDeclarations(CXTranslationUnit unit, llvm::StringRef nameSpace,
                           llvm::StringRef headerPath);
  void importCHeaders(llvm::ArrayRef<std::string> headers,
                      llvm::StringRef nameSpace);
};

void CImporter::Impl::makeStorageFields(
    uint64_t size, uint64_t align,
    llvm::SmallVectorImpl<semir::TypeId> &fields) {
  if (size == 0)
    size = 1;
  semir::TypeId byte = Module.Types.addInteger(8);
  fields.push_back(Module.Types.addArray(byte, size));
  if (align <= 1 || (align != 2 && align != 4 && align != 8 && align != 16))
    return;
  semir::TypeId unit =
      Module.Types.addInteger(static_cast<unsigned>(align * 8));
  fields.push_back(Module.Types.addArray(unit, 0));
}

CImporter::Impl::CRecordLayout
CImporter::Impl::buildCRecordLayout(CXType type) {
  CRecordLayout layout;
  long long sizeValue = clang_Type_getSizeOf(type);
  long long alignValue = clang_Type_getAlignOf(type);
  uint64_t size = static_cast<uint64_t>(sizeValue > 0 ? sizeValue : 0);
  uint64_t align = static_cast<uint64_t>(alignValue > 0 ? alignValue : 1);
  struct Field {
    semir::TypeId Type;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    uint64_t Align = 1;
    bool BitField = false;
  };
  llvm::SmallVector<Field, 0> fields;
  struct Context {
    CImporter::Impl *Self;
    llvm::SmallVectorImpl<Field> *Fields;
  };
  Context context{this, &fields};
  auto typedVisitor = [](CXCursor cursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    Field field;
    CXType fieldType = clang_getCursorType(cursor);
    field.Type = context.Self->convertCType(fieldType);
    long long fieldSize = clang_Type_getSizeOf(fieldType);
    long long fieldAlign = clang_Type_getAlignOf(fieldType);
    field.Size = static_cast<uint64_t>(fieldSize > 0 ? fieldSize : 0);
    field.Align = static_cast<uint64_t>(fieldAlign > 0 ? fieldAlign : 1);
    long long offset = clang_Cursor_getOffsetOfField(cursor);
    field.Offset = static_cast<uint64_t>(offset > 0 ? offset : 0) / 8;
    field.BitField = clang_Cursor_isBitField(cursor) != 0;
    context.Fields->push_back(field);
    return CXVisit_Continue;
  };
  clang_Type_visitFields(type, typedVisitor, &context);

  bool isUnion =
      clang_getCursorKind(clang_getTypeDeclaration(type)) == CXCursor_UnionDecl;
  bool hasBitField = false;
  bool hasFlexible = false;
  for (const Field &field : fields) {
    hasBitField |= field.BitField;
    if (field.Size == 0)
      hasFlexible = true;
  }
  if (isUnion || hasBitField || fields.empty() || size == 0 || hasFlexible) {
    makeStorageFields(size, align, layout.Fields);
    layout.Packed = false;
    return layout;
  }

  auto alignUp = [](uint64_t value, uint64_t alignment) {
    if (alignment <= 1)
      return value;
    return (value + alignment - 1) / alignment * alignment;
  };
  uint64_t packedOffset = 0;
  uint64_t naturalOffset = 0;
  uint64_t maxAlign = 1;
  bool packedMatches = true;
  bool naturalMatches = true;
  uint64_t packedSize = 0;
  uint64_t naturalSize = 0;
  for (const Field &field : fields) {
    packedMatches &= field.Offset == packedOffset;
    naturalOffset = alignUp(naturalOffset, field.Align);
    naturalMatches &= field.Offset == naturalOffset;
    packedOffset += field.Size;
    naturalOffset += field.Size;
    packedSize = packedOffset;
    naturalSize = naturalOffset;
    maxAlign = std::max(maxAlign, field.Align);
  }
  naturalSize = alignUp(naturalSize, maxAlign);
  if (packedMatches && size == packedSize && align == 1) {
    layout.Packed = true;
  } else if (!(naturalMatches && size == naturalSize && align == maxAlign)) {
    makeStorageFields(size, align, layout.Fields);
    layout.Packed = false;
    return layout;
  }
  for (const Field &field : fields)
    layout.Fields.push_back(field.Type);
  return layout;
}

semir::TypeId CImporter::Impl::convertCType(CXType type) {
  type = clang_getCanonicalType(type);
  switch (type.kind) {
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
    long long size = clang_Type_getSizeOf(type);
    return Module.Types.addInteger(size > 0 ? static_cast<unsigned>(size * 8)
                                            : 64);
  }
  case CXType_Float:
    return Module.Types.addFloat(semir::FloatKind::Float);
  case CXType_Double:
    return Module.Types.addFloat(semir::FloatKind::Double);
  case CXType_LongDouble: {
    llvm::Triple triple(Options.TargetTriple.empty()
                            ? llvm::sys::getDefaultTargetTriple()
                            : Options.TargetTriple);
    long long size = clang_Type_getSizeOf(type);
    if (size == 8)
      return Module.Types.addFloat(semir::FloatKind::Double);
    if (triple.isPPC())
      return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
    if (triple.isX86())
      return Module.Types.addFloat(semir::FloatKind::X86_FP80);
    return Module.Types.addFloat(semir::FloatKind::FP128);
  }
  case CXType_Pointer:
  case CXType_BlockPointer:
  case CXType_MemberPointer:
    return Module.Types.addPointer(Module.VoidType, 0);
  case CXType_Enum: {
    CXString spelling = clang_getTypeSpelling(type);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    std::string key = CRecordNamespace + ":" + name;
    auto existing = CRecordTypes.find(key);
    if (existing != CRecordTypes.end())
      return existing->second;
    CXCursor declaration = clang_getTypeDeclaration(type);
    CXType underlying = clang_getEnumDeclIntegerType(declaration);
    semir::TypeId result = underlying.kind == CXType_Invalid
                               ? Module.Types.addInteger(32)
                               : convertCType(underlying);
    CRecordTypes[key] = result;
    return result;
  }
  case CXType_Elaborated:
    return convertCType(clang_Type_getNamedType(type));
  case CXType_Attributed:
    return convertCType(clang_Type_getModifiedType(type));
  case CXType_ConstantArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    return count > 0 ? Module.Types.addArray(convertCType(element),
                                             static_cast<uint64_t>(count))
                     : Module.Types.addPointer(Module.VoidType, 0);
  }
  case CXType_IncompleteArray:
  case CXType_VariableArray:
    return Module.Types.addPointer(Module.VoidType, 0);
  case CXType_Vector: {
    CXType element = clang_getElementType(type);
    long long count = clang_getNumElements(type);
    return count > 0
               ? Module.Types.addVector(convertCType(element),
                                        static_cast<uint64_t>(count), false)
               : Module.Types.addInteger(32);
  }
  case CXType_FunctionProto: {
    semir::TypeId result = convertCType(clang_getResultType(type));
    llvm::SmallVector<semir::TypeId, 0> parameters;
    int argumentCount = clang_getNumArgTypes(type);
    for (int i = 0; i < argumentCount; ++i)
      parameters.push_back(convertCType(clang_getArgType(type, i)));
    return Module.Types.addFunction(result, parameters,
                                    clang_isFunctionTypeVariadic(type) != 0);
  }
  case CXType_Record: {
    CXString spelling = clang_getTypeSpelling(type);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    if (name.empty())
      name = "anonymous";
    std::string key = CRecordNamespace + ":" + name;
    auto existing = CRecordTypes.find(key);
    if (existing != CRecordTypes.end())
      return existing->second;
    CRecordLayout layout = buildCRecordLayout(type);
    semir::TypeId record =
        Module.Types.addStruct(layout.Fields, layout.Packed, semir::NameId());
    CRecordTypes[key] = record;
    return record;
  }
  default:
    return Module.Types.addInteger(32);
  }
}

void CImporter::Impl::classifyCAbi(CXType type, uint64_t offset,
                                   CAbiClassInfo &info) {
  type = clang_getCanonicalType(type);
  uint64_t size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(type)));
  size_t first = static_cast<size_t>(offset / 8);
  size_t last =
      static_cast<size_t>((offset + std::max<uint64_t>(size, 1) - 1) / 8);
  if (info.Classes.size() <= last) {
    info.Classes.resize(last + 1, CAbiClass::None);
    info.FloatCounts.resize(last + 1, 0);
    info.DoubleCounts.resize(last + 1, 0);
    info.Coverage.resize(last + 1, 0);
  }
  auto cover = [&]() {
    for (size_t i = first; i <= last; ++i) {
      uint64_t chunkStart = i * 8;
      uint64_t end = std::min<uint64_t>(offset + std::max<uint64_t>(size, 1),
                                        chunkStart + 8);
      if (end > chunkStart)
        info.Coverage[i] =
            std::max<uint64_t>(info.Coverage[i], end - chunkStart);
    }
  };
  auto merge = [](CAbiClass lhs, CAbiClass rhs) {
    if (lhs == CAbiClass::Memory || rhs == CAbiClass::Memory)
      return CAbiClass::Memory;
    if (lhs == CAbiClass::None)
      return rhs;
    if (rhs == CAbiClass::None)
      return lhs;
    if (lhs == CAbiClass::Integer || rhs == CAbiClass::Integer)
      return CAbiClass::Integer;
    return CAbiClass::SSE;
  };
  switch (type.kind) {
  case CXType_Float:
  case CXType_Double: {
    cover();
    for (size_t i = first; i <= last; ++i)
      info.Classes[i] = merge(info.Classes[i], CAbiClass::SSE);
    if (type.kind == CXType_Float)
      ++info.FloatCounts[first];
    else
      ++info.DoubleCounts[first];
    return;
  }
  case CXType_LongDouble:
  case CXType_Complex:
  case CXType_Float128:
    info.Unsupported = true;
    return;
  case CXType_Record: {
    CXCursor declaration = clang_getTypeDeclaration(type);
    bool isUnion = clang_getCursorKind(declaration) == CXCursor_UnionDecl;
    struct Context {
      CImporter::Impl *Self;
      uint64_t Offset;
      bool IsUnion;
      CAbiClassInfo *Info;
    } context{this, offset, isUnion, &info};
    auto visitor = [](CXCursor cursor, CXClientData data) {
      Context &context = *static_cast<Context *>(data);
      uint64_t fieldOffset = context.Offset;
      if (!context.IsUnion) {
        long long bits = clang_Cursor_getOffsetOfField(cursor);
        if (bits < 0) {
          context.Info->Unsupported = true;
          return CXVisit_Continue;
        }
        fieldOffset += static_cast<uint64_t>(bits) / 8;
      }
      if (clang_Cursor_isBitField(cursor)) {
        size_t index = static_cast<size_t>(fieldOffset / 8);
        if (context.Info->Classes.size() <= index) {
          context.Info->Classes.resize(index + 1, CAbiClass::None);
          context.Info->FloatCounts.resize(index + 1, 0);
          context.Info->DoubleCounts.resize(index + 1, 0);
          context.Info->Coverage.resize(index + 1, 0);
        }
        context.Info->Coverage[index] = 8;
        context.Info->Classes[index] = CAbiClass::Integer;
        return CXVisit_Continue;
      }
      context.Self->classifyCAbi(clang_getCursorType(cursor), fieldOffset,
                                 *context.Info);
      return CXVisit_Continue;
    };
    clang_Type_visitFields(type, visitor, &context);
    return;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    uint64_t elementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(element)));
    if (count < 0 || elementSize == 0) {
      info.Unsupported = true;
      return;
    }
    for (long long i = 0; i < count; ++i)
      classifyCAbi(element, offset + static_cast<uint64_t>(i) * elementSize,
                   info);
    return;
  }
  case CXType_Elaborated:
    classifyCAbi(clang_Type_getNamedType(type), offset, info);
    return;
  case CXType_Attributed:
    classifyCAbi(clang_Type_getModifiedType(type), offset, info);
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
    cover();
    for (size_t i = first; i <= last; ++i)
      info.Classes[i] = merge(info.Classes[i], CAbiClass::Integer);
    return;
  default:
    info.Unsupported = true;
    return;
  }
}

CAbiTarget CImporter::Impl::cAbiTarget() const {
  std::string target = Options.TargetTriple;
  if (target.empty())
    target = llvm::sys::getDefaultTargetTriple();
  llvm::Triple triple(target);
  if (triple.isX86()) {
    if (!triple.isArch64Bit())
      return CAbiTarget::X86_32;
    return triple.isOSWindows() ? CAbiTarget::Win64 : CAbiTarget::X86_64;
  }
  if (triple.isAArch64())
    return CAbiTarget::AArch64;
  if (triple.isARM())
    return CAbiTarget::ARM32;
  if (triple.isRISCV())
    return triple.isArch64Bit() ? CAbiTarget::RISCV64 : CAbiTarget::RISCV32;
  if (triple.isPPC() && triple.isArch64Bit())
    return CAbiTarget::PPC64;
  return CAbiTarget::Other;
}

bool CImporter::Impl::collectCAbiLeaves(CXType type, uint64_t offset,
                                        llvm::SmallVectorImpl<CAbiLeaf> &leaves,
                                        unsigned depth) {
  if (depth > 32)
    return false;
  type = clang_getCanonicalType(type);
  uint64_t size =
      static_cast<uint64_t>(std::max<long long>(0, clang_Type_getSizeOf(type)));
  auto addLeaf = [&](CXType leaf) {
    CAbiLeaf entry;
    entry.Type = leaf;
    entry.Offset = offset;
    entry.Size = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(leaf)));
    leaves.push_back(entry);
  };
  switch (type.kind) {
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
    addLeaf(type);
    return true;
  case CXType_Record: {
    CXCursor declaration = clang_getTypeDeclaration(type);
    if (clang_getCursorKind(declaration) == CXCursor_UnionDecl)
      return false;
    struct Context {
      CImporter::Impl *Self;
      uint64_t Offset;
      llvm::SmallVectorImpl<CAbiLeaf> *Leaves;
      bool Supported;
    } context{this, offset, &leaves, true};
    auto visitor = [](CXCursor cursor, CXClientData data) {
      Context &context = *static_cast<Context *>(data);
      if (clang_Cursor_isBitField(cursor)) {
        context.Supported = false;
        return CXVisit_Continue;
      }
      long long bits = clang_Cursor_getOffsetOfField(cursor);
      if (bits < 0) {
        context.Supported = false;
        return CXVisit_Continue;
      }
      if (!context.Self->collectCAbiLeaves(clang_getCursorType(cursor),
                                           context.Offset +
                                               static_cast<uint64_t>(bits) / 8,
                                           *context.Leaves, 0))
        context.Supported = false;
      return CXVisit_Continue;
    };
    clang_Type_visitFields(type, visitor, &context);
    return context.Supported;
  }
  case CXType_ConstantArray:
  case CXType_IncompleteArray:
  case CXType_VariableArray: {
    CXType element = clang_getArrayElementType(type);
    long long count = clang_getArraySize(type);
    uint64_t elementSize = static_cast<uint64_t>(
        std::max<long long>(0, clang_Type_getSizeOf(element)));
    if (count < 0 || elementSize == 0)
      return false;
    for (long long i = 0; i < count; ++i)
      if (!collectCAbiLeaves(element,
                             offset + static_cast<uint64_t>(i) * elementSize,
                             leaves, depth + 1))
        return false;
    return true;
  }
  case CXType_Elaborated:
    return collectCAbiLeaves(clang_Type_getNamedType(type), offset, leaves,
                             depth + 1);
  case CXType_Attributed:
    return collectCAbiLeaves(clang_Type_getModifiedType(type), offset, leaves,
                             depth + 1);
  default:
    (void)size;
    return false;
  }
}

CAbiInfo CImporter::Impl::classifyCAggregate(CXType type, bool isReturn,
                                             semir::TypeId logical) {
  CAbiInfo info;
  info.LogicalType = logical.isValid() ? logical : convertCType(type);
  CXType canonical = clang_getCanonicalType(type);
  if (canonical.kind != CXType_Record && canonical.kind != CXType_Complex)
    return info;
  info.Aggregate = true;
  info.Size = static_cast<uint64_t>(
      std::max<long long>(0, clang_Type_getSizeOf(canonical)));
  info.Align = static_cast<uint64_t>(
      std::max<long long>(1, clang_Type_getAlignOf(canonical)));
  if (info.Size == 0) {
    info.Supported = false;
    return info;
  }
  info.StorageSize = info.Size;

  auto setMemoryAbi = [&]() {
    if (isReturn) {
      info.SRet = true;
      info.AbiReturn = Module.VoidType;
    } else {
      info.ByVal = true;
    }
  };
  auto setIntegerCoercion = [&](uint64_t size) {
    semir::TypeId part;
    if (size <= 8) {
      part = Module.Types.addInteger(static_cast<unsigned>(size * 8));
    } else {
      semir::TypeId i64 = Module.Types.addInteger(64);
      part = Module.Types.addArray(i64, 2);
      info.StorageSize = std::max<uint64_t>(info.StorageSize, 16);
    }
    info.ParamParts.push_back(CAbiPart{part, 0});
    if (isReturn) {
      info.ReturnParts.push_back(CAbiPart{part, 0});
      info.AbiReturn = part;
    }
  };
  auto addStructReturn = [&]() {
    if (!isReturn)
      return;
    if (info.ReturnParts.size() == 1) {
      info.AbiReturn = info.ReturnParts[0].Type;
      return;
    }
    llvm::SmallVector<semir::TypeId, 2> types;
    for (const CAbiPart &part : info.ReturnParts)
      types.push_back(part.Type);
    info.AbiReturn = Module.Types.addStruct(types, false, semir::NameId());
  };

  auto setIntegerParts = [&](uint64_t size, unsigned unitBits) {
    unsigned unitBytes = unitBits / 8;
    if (unitBytes == 0)
      unitBytes = 1;
    uint64_t offset = 0;
    while (offset < size) {
      uint64_t bytes = std::min<uint64_t>(unitBytes, size - offset);
      unsigned bits = static_cast<unsigned>(bytes * 8);
      semir::TypeId part = Module.Types.addInteger(bits);
      info.ParamParts.push_back(CAbiPart{part, offset});
      if (isReturn)
        info.ReturnParts.push_back(CAbiPart{part, offset});
      offset += bytes;
    }
    info.StorageSize = std::max<uint64_t>(info.StorageSize, size);
    if (isReturn)
      addStructReturn();
  };

  auto setWordParts = [&](uint64_t size, unsigned unitBits) {
    unsigned unitBytes = unitBits / 8;
    if (unitBytes == 0)
      unitBytes = 1;
    uint64_t offset = 0;
    while (offset < size) {
      semir::TypeId part = Module.Types.addInteger(unitBits);
      info.ParamParts.push_back(CAbiPart{part, offset});
      if (isReturn)
        info.ReturnParts.push_back(CAbiPart{part, offset});
      offset += unitBytes;
    }
    info.StorageSize = std::max<uint64_t>(info.StorageSize, size);
    if (isReturn)
      addStructReturn();
  };

  CAbiTarget target = cAbiTarget();
  if (target == CAbiTarget::X86_64) {
    CAbiClassInfo classes;
    classifyCAbi(canonical, 0, classes);
    if (classes.Unsupported || classes.Classes.empty()) {
      info.Supported = false;
      return info;
    }
    for (size_t i = 0; i != classes.Classes.size(); ++i) {
      if (classes.Classes[i] == CAbiClass::Memory ||
          classes.Classes[i] == CAbiClass::None) {
        info.Supported = false;
        return info;
      }
    }
    if (info.Size > 16) {
      setMemoryAbi();
      return info;
    }

    semir::TypeId floatType = Module.Types.addFloat(semir::FloatKind::Float);
    semir::TypeId doubleType = Module.Types.addFloat(semir::FloatKind::Double);
    auto chunkType = [&](size_t index) -> semir::TypeId {
      CAbiClass kind = classes.Classes[index];
      if (kind == CAbiClass::Integer) {
        uint64_t bytes = info.Size - index * 8;
        if (classes.Classes.size() > 1 && classes.Coverage[index] != 0)
          bytes = std::min<uint64_t>(bytes, classes.Coverage[index]);
        unsigned bits = static_cast<unsigned>(
            std::max<uint64_t>(8, std::min<uint64_t>(64, bytes * 8)));
        return Module.Types.addInteger(bits);
      }
      if (classes.DoubleCounts[index] != 0)
        return doubleType;
      if (classes.FloatCounts[index] >= 2)
        return Module.Types.addVector(floatType, 2, false);
      return floatType;
    };
    for (size_t i = 0; i != classes.Classes.size(); ++i) {
      CAbiPart part{chunkType(i), i * 8};
      info.ParamParts.push_back(part);
      info.ReturnParts.push_back(part);
    }
    addStructReturn();
    return info;
  }

  if (target == CAbiTarget::Win64) {
    bool direct =
        info.Size == 1 || info.Size == 2 || info.Size == 4 || info.Size == 8;
    if (direct)
      setIntegerCoercion(info.Size);
    else
      setMemoryAbi();
    return info;
  }

  if (target == CAbiTarget::X86_32) {
    if (isReturn) {
      setMemoryAbi();
      return info;
    }
    if (info.Size == 4 || info.Size == 8)
      setIntegerParts(info.Size, 32);
    else
      setMemoryAbi();
    return info;
  }

  llvm::SmallVector<CAbiLeaf, 8> leaves;
  bool leavesSupported = collectCAbiLeaves(canonical, 0, leaves);
  if (target == CAbiTarget::ARM32) {
    if (leavesSupported && !leaves.empty() && leaves.size() <= 4) {
      bool homogeneous = true;
      CXType element = clang_getCanonicalType(leaves[0].Type);
      bool floating =
          element.kind == CXType_Float || element.kind == CXType_Double;
      for (const CAbiLeaf &leaf : leaves) {
        CXType leafType = clang_getCanonicalType(leaf.Type);
        if (!clang_equalTypes(leafType, element) ||
            leaf.Type.kind != element.kind)
          homogeneous = false;
      }
      uint64_t elementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(element)));
      if (floating && homogeneous && elementSize != 0 &&
          info.Size == elementSize * leaves.size()) {
        info.ParamParts.push_back(CAbiPart{info.LogicalType, 0});
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, elementSize * leaves.size());
        if (isReturn)
          info.AbiReturn = info.LogicalType;
        return info;
      }
    }
    if (isReturn) {
      if (info.Size <= 4)
        setWordParts(info.Size, 32);
      else
        setMemoryAbi();
      return info;
    }
    if (info.Size <= 8)
      setWordParts(info.Size, 32);
    else
      setMemoryAbi();
    return info;
  }

  if (target == CAbiTarget::PPC64) {
    if (leavesSupported && !leaves.empty() && info.Size <= 16) {
      bool homogeneous = true;
      CXType element = clang_getCanonicalType(leaves[0].Type);
      bool floating =
          element.kind == CXType_Float || element.kind == CXType_Double;
      for (const CAbiLeaf &leaf : leaves) {
        CXType leafType = clang_getCanonicalType(leaf.Type);
        if (!clang_equalTypes(leafType, element) ||
            leaf.Type.kind != element.kind)
          homogeneous = false;
      }
      uint64_t elementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(element)));
      if (floating && homogeneous && elementSize != 0 &&
          info.Size == elementSize * leaves.size()) {
        semir::TypeId elementType = convertCType(element);
        semir::TypeId array = Module.Types.addArray(elementType, leaves.size());
        info.ParamParts.push_back(CAbiPart{array, 0});
        info.ReturnParts.push_back(CAbiPart{array, 0});
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, elementSize * leaves.size());
        if (isReturn)
          info.AbiReturn = array;
        return info;
      }
    }
    if (info.Size > 16)
      setMemoryAbi();
    else
      setIntegerCoercion(info.Size);
    return info;
  }

  if (target == CAbiTarget::AArch64) {
    if (leavesSupported && !leaves.empty() && leaves.size() <= 4) {
      bool homogeneous = true;
      CXType element = clang_getCanonicalType(leaves[0].Type);
      bool floating =
          element.kind == CXType_Float || element.kind == CXType_Double;
      for (const CAbiLeaf &leaf : leaves) {
        CXType leafType = clang_getCanonicalType(leaf.Type);
        if (!clang_equalTypes(leafType, element) ||
            leaf.Type.kind != element.kind)
          homogeneous = false;
      }
      uint64_t elementSize = static_cast<uint64_t>(
          std::max<long long>(0, clang_Type_getSizeOf(element)));
      if (floating && homogeneous && elementSize != 0 &&
          info.Size == elementSize * leaves.size()) {
        semir::TypeId elementType = convertCType(element);
        semir::TypeId array = Module.Types.addArray(elementType, leaves.size());
        info.ParamParts.push_back(CAbiPart{array, 0});
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, elementSize * leaves.size());
        info.AlignStack = true;
        if (isReturn)
          info.AbiReturn = info.LogicalType;
        return info;
      }
    }
    if (info.Size > 16) {
      setMemoryAbi();
      return info;
    }
    setIntegerCoercion(info.Size);
    return info;
  }

  if (target == CAbiTarget::RISCV64 || target == CAbiTarget::RISCV32) {
    bool hasFloating = false;
    for (const CAbiLeaf &leaf : leaves) {
      CXType leafType = clang_getCanonicalType(leaf.Type);
      hasFloating |=
          leafType.kind == CXType_Float || leafType.kind == CXType_Double;
    }
    uint64_t registerBytes = target == CAbiTarget::RISCV64 ? 16 : 8;
    if (leavesSupported && !leaves.empty() && leaves.size() <= 2 &&
        hasFloating && info.Size <= registerBytes) {
      for (const CAbiLeaf &leaf : leaves) {
        CAbiPart part{convertCType(leaf.Type), leaf.Offset};
        info.ParamParts.push_back(part);
        info.ReturnParts.push_back(part);
        info.StorageSize =
            std::max<uint64_t>(info.StorageSize, leaf.Offset + leaf.Size);
      }
      addStructReturn();
      return info;
    }
    if (info.Size > registerBytes) {
      setMemoryAbi();
      return info;
    }
    if (target == CAbiTarget::RISCV32)
      setIntegerParts(info.Size, 32);
    else
      setIntegerCoercion(info.Size);
    return info;
  }

  if (info.Size > 16) {
    setMemoryAbi();
    return info;
  }
  setIntegerCoercion(info.Size);
  return info;
}

bool CImporter::Impl::isCAbiAggregate(semir::TypeId type) const {
  semir::TypeKind kind = Module.Types.get(type).Kind;
  return kind == semir::TypeKind::Struct || kind == semir::TypeKind::Array ||
         kind == semir::TypeKind::Vector;
}

bool CImporter::Impl::buildCAbiSource(semir::TypeId returnType,
                                      llvm::ArrayRef<semir::TypeId> params,
                                      std::string &source, std::string &error) {
  llvm::DenseMap<uint32_t, std::string> names;
  std::string declarations;
  unsigned counter = 0;
  bool supported = true;

  auto fail = [&](llvm::StringRef message) {
    if (supported)
      error = message.str();
    supported = false;
    return std::string("void");
  };
  std::function<std::string(semir::TypeId)> typeName =
      [&](semir::TypeId id) -> std::string {
    if (!supported)
      return "void";
    const semir::Type &type = Module.Types.get(id);
    switch (type.Kind) {
    case semir::TypeKind::Void:
      return "void";
    case semir::TypeKind::Integer:
      switch (type.Data0) {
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
        return fail("C export does not support integer width i" +
                    llvm::Twine(type.Data0).str());
      }
    case semir::TypeKind::Float:
      switch (static_cast<semir::FloatKind>(type.Data0)) {
      case semir::FloatKind::Float:
        return "float";
      case semir::FloatKind::Double:
        return "double";
      case semir::FloatKind::X86_FP80:
        return "long double";
      default:
        return fail("C export does not support this floating-point type");
      }
    case semir::TypeKind::Pointer:
      return "void *";
    case semir::TypeKind::Array: {
      std::string element = typeName(semir::TypeId(type.Data0));
      if (!supported)
        return "void";
      std::string name = "__pllvm_abi_array_" + llvm::Twine(counter++).str();
      declarations += "typedef " + element + " " + name + "[" +
                      llvm::Twine(type.Data1).str() + "];\n";
      return name;
    }
    case semir::TypeKind::Struct: {
      if (type.Flags & 2)
        return fail("C export does not support opaque structs");
      auto existing = names.find(id.getRawEncoding());
      if (existing != names.end())
        return existing->second;
      std::string name = "__pllvm_abi_struct_" + llvm::Twine(counter++).str();
      names[id.getRawEncoding()] = name;
      llvm::ArrayRef<semir::TypeId> fields =
          Module.Types.getTypeList(type.Data0, type.Data1);
      if (fields.empty())
        return fail("C export does not support empty structs");
      llvm::SmallVector<std::string, 4> fieldNames;
      for (semir::TypeId field : fields)
        fieldNames.push_back(typeName(field));
      if (!supported)
        return "void";
      bool packed = (type.Flags & 1) != 0;
      if (packed)
        declarations += "#pragma pack(push, 1)\n";
      declarations += "typedef struct { ";
      for (size_t i = 0; i != fieldNames.size(); ++i) {
        if (i)
          declarations += " ";
        declarations += fieldNames[i] + " f" + llvm::Twine(i).str() + ";";
      }
      declarations += " } " + name + ";\n";
      if (packed)
        declarations += "#pragma pack(pop)\n";
      return name;
    }
    case semir::TypeKind::Vector:
      return fail("C export does not support vector types");
    default:
      return fail("C export does not support this type");
    }
  };

  semir::TypeKind returnKind = Module.Types.get(returnType).Kind;
  if (returnKind == semir::TypeKind::Array ||
      returnKind == semir::TypeKind::Vector) {
    error = "C export does not support array or vector returns";
    return false;
  }
  std::string returnName = typeName(returnType);
  if (!supported) {
    source = declarations;
    return false;
  }
  std::string signature = returnName + " __pllvm_export_abi(";
  if (params.empty())
    signature += "void";
  for (size_t i = 0; i != params.size(); ++i) {
    semir::TypeKind kind = Module.Types.get(params[i]).Kind;
    if (kind == semir::TypeKind::Array || kind == semir::TypeKind::Vector) {
      error = "C export does not support array or vector parameters";
      source = declarations;
      return false;
    }
    if (i)
      signature += ", ";
    signature += typeName(params[i]) + " p" + llvm::Twine(i).str();
  }
  if (!supported) {
    source = declarations;
    return false;
  }
  signature += ");\n";
  source = declarations + signature;
  return true;
}

bool CImporter::Impl::classifyCAbiSignature(
    semir::TypeId returnType, llvm::ArrayRef<semir::TypeId> params,
    CAbiInfo &returnAbi, llvm::SmallVectorImpl<CAbiInfo> &parameterAbi) {
  llvm::SmallVector<semir::TypeId, 0> logicalParams(params.begin(),
                                                    params.end());
  returnAbi = CAbiInfo();
  returnAbi.LogicalType = returnType;
  parameterAbi.clear();
  parameterAbi.resize(logicalParams.size());
  for (size_t i = 0; i != logicalParams.size(); ++i)
    parameterAbi[i].LogicalType = logicalParams[i];
  bool aggregate = isCAbiAggregate(returnType);
  for (semir::TypeId param : logicalParams)
    aggregate |= isCAbiAggregate(param);
  if (!aggregate)
    return true;

  std::string source;
  std::string error;
  if (!buildCAbiSource(returnType, logicalParams, source, error)) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot export C ABI signature: " + error});
    return false;
  }

  std::string triple = Options.TargetTriple;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  std::string target = "-target";
  llvm::SmallVector<const char *, 8> arguments;
  arguments.push_back("-x");
  arguments.push_back("c-header");
  arguments.push_back(target.c_str());
  arguments.push_back(triple.c_str());
  arguments.push_back("-std=c11");

  CXIndex index = clang_createIndex(0, 0);
  CXUnsavedFile unsaved{"pllvm_c_export.c", source.c_str(), source.size()};
  CXTranslationUnit unit = clang_parseTranslationUnit(
      index, unsaved.Filename, arguments.data(),
      static_cast<int>(arguments.size()), &unsaved, 1, CXTranslationUnit_None);
  if (!unit) {
    clang_disposeIndex(index);
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot classify the C ABI of an exported function"});
    return false;
  }

  struct Context {
    CXCursor Function;
  } context;
  context.Function = clang_getNullCursor();
  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXString spelling = clang_getCursorSpelling(cursor);
    bool match =
        llvm::StringRef(clang_getCString(spelling)) == "__pllvm_export_abi";
    clang_disposeString(spelling);
    if (!match)
      return CXChildVisit_Continue;
    context.Function = cursor;
    return CXChildVisit_Break;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);

  bool supported = !clang_Cursor_isNull(context.Function);
  if (supported) {
    CXType functionType = clang_getCursorType(context.Function);
    returnAbi =
        classifyCAggregate(clang_getResultType(functionType), true, returnType);
    supported &= returnAbi.Supported;
    int argumentCount = clang_getNumArgTypes(functionType);
    supported &= argumentCount == static_cast<int>(logicalParams.size());
    for (int i = 0; supported && i < argumentCount; ++i) {
      parameterAbi[i] = classifyCAggregate(clang_getArgType(functionType, i),
                                           false, logicalParams[i]);
      supported &= parameterAbi[i].Supported;
    }
  }
  if (!supported) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"unsupported C ABI for an exported aggregate"});
  }

  unsigned diagnosticCount = clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i != diagnosticCount; ++i) {
    CXDiagnostic diagnostic = clang_getDiagnostic(unit, i);
    if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      CXString message = clang_getDiagnosticSpelling(diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C ABI classifier: ") + clang_getCString(message)});
      clang_disposeString(message);
    }
    clang_disposeDiagnostic(diagnostic);
  }
  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
  return supported;
}

semir::AttributeId
CImporter::Impl::makeCAbiExtensionAttribute(semir::TypeId type) {
  const semir::Type &record = Module.Types.get(type);
  if (record.Kind != semir::TypeKind::Integer)
    return semir::AttributeId();
  llvm::StringRef name;
  switch (cAbiTarget()) {
  case CAbiTarget::RISCV64:
  case CAbiTarget::RISCV32:
    if (record.Data0 == 1)
      name = "zeroext";
    else if (record.Data0 > 1 && record.Data0 < 32)
      name = "signext";
    break;
  case CAbiTarget::X86_64:
  case CAbiTarget::Win64:
  case CAbiTarget::X86_32:
    if (record.Data0 == 1)
      name = "zeroext";
    break;
  case CAbiTarget::AArch64:
  case CAbiTarget::ARM32:
  case CAbiTarget::PPC64:
  case CAbiTarget::Other:
    break;
  }
  if (name.empty())
    return semir::AttributeId();
  semir::Attribute attribute;
  attribute.Kind = semir::AttributeKind::Enum;
  attribute.Name = Module.Names.add(name);
  return Module.Attributes.add(attribute);
}

semir::AttributeId
CImporter::Impl::makeCImportExtensionAttribute(CXType type, bool parameter) {
  type = clang_getCanonicalType(type);
  CAbiTarget target = cAbiTarget();
  llvm::StringRef name;
  auto signedInteger = [&](bool isSigned) {
    if (target == CAbiTarget::RISCV64)
      name = isSigned ? "signext" : "zeroext";
  };
  std::string tripleName = Options.TargetTriple;
  if (tripleName.empty())
    tripleName = llvm::sys::getDefaultTargetTriple();
  llvm::Triple triple(tripleName);
  switch (type.kind) {
  case CXType_Vector:
    if (parameter && target == CAbiTarget::X86_32 && triple.isOSWindows())
      name = "inreg";
    break;
  case CXType_Bool:
    if (target == CAbiTarget::RISCV64 ||
        (target == CAbiTarget::X86_64 && !parameter))
      name = "zeroext";
    break;
  case CXType_Char_S:
  case CXType_SChar:
  case CXType_Short:
    signedInteger(true);
    break;
  case CXType_Char_U:
  case CXType_UChar:
  case CXType_UShort:
    signedInteger(false);
    break;
  default:
    break;
  }
  if (name.empty())
    return semir::AttributeId();
  semir::Attribute attribute;
  attribute.Kind = semir::AttributeKind::Enum;
  attribute.Name = Module.Names.add(name);
  return Module.Attributes.add(attribute);
}

void CImporter::Impl::addTargetExtensionAttributes(semir::Function &function) {
  if (function.IsDeclaration || function.HasCExport)
    return;
  CAbiTarget target = cAbiTarget();
  auto hasExtension = [&](llvm::ArrayRef<semir::AttributeId> attrs) {
    for (semir::AttributeId id : attrs) {
      llvm::StringRef name = Module.Names.get(Module.Attributes.get(id).Name);
      if (name == "signext" || name == "zeroext")
        return true;
    }
    return false;
  };
  auto add = [&](llvm::SmallVectorImpl<semir::AttributeId> &attrs,
                 semir::TypeId type, bool parameter) {
    const semir::Type &record = Module.Types.get(type);
    if (record.Kind != semir::TypeKind::Integer || hasExtension(attrs))
      return;
    llvm::StringRef name;
    if (target == CAbiTarget::RISCV64) {
      if (record.Data0 == 1)
        name = "zeroext";
      else if (record.Data0 > 1 && record.Data0 < 32)
        name = "signext";
    } else if (target == CAbiTarget::X86_64 && !parameter &&
               record.Data0 == 1) {
      name = "zeroext";
    }
    if (name.empty())
      return;
    semir::Attribute attribute;
    attribute.Kind = semir::AttributeKind::Enum;
    attribute.Name = Module.Names.add(name);
    attrs.push_back(Module.Attributes.add(attribute));
  };
  const semir::Type &functionType = Module.Types.get(function.Type);
  add(function.ReturnAttributes, semir::TypeId(functionType.Data0), false);
  function.ParamAttributes.resize(function.Params.size());
  for (size_t i = 0; i != function.Params.size(); ++i) {
    semir::TypeId type = Module.Values.get(function.Params[i]).Type;
    add(function.ParamAttributes[i], type, true);
  }
}

void CImporter::Impl::createCExportWrapper(
    semir::FunctionId sourceId, llvm::ArrayRef<CAbiInfo> parameterAbi,
    CAbiInfo returnAbi) {
  semir::Function &source = Module.Functions[sourceId.getRawEncoding()];
  std::string sourceName = Module.Names.get(source.Name).str();
  std::string exportName = source.CExportName.isValid()
                               ? Module.Names.get(source.CExportName).str()
                               : sourceName;
  const semir::Type sourceFunctionType = Module.Types.get(source.Type);
  semir::TypeId logicalReturn(sourceFunctionType.Data0);
  llvm::SmallVector<semir::TypeId, 0> logicalParams(
      Module.Types
          .getTypeList(sourceFunctionType.Data1, sourceFunctionType.Data2)
          .begin(),
      Module.Types
          .getTypeList(sourceFunctionType.Data1, sourceFunctionType.Data2)
          .end());
  bool varArg = (sourceFunctionType.Flags & 1) != 0;

  semir::TypeId sourceType = source.Type;
  static unsigned exportCounter = 0;
  std::string internalName =
      "__pllvm_c_export_" + std::to_string(exportCounter++) + "_" + sourceName;
  source.Name = Module.Names.add(internalName);
  source.Link = semir::Linkage::Internal;
  source.CExportName = Module.Names.add(exportName);

  llvm::SmallVector<semir::TypeId, 8> abiParams;
  if (returnAbi.SRet)
    abiParams.push_back(Module.Types.addPointer(logicalReturn, 0));
  for (const CAbiInfo &info : parameterAbi) {
    if (!info.Aggregate)
      abiParams.push_back(info.LogicalType);
    else if (info.ByVal)
      abiParams.push_back(Module.Types.addPointer(info.LogicalType, 0));
    else
      for (const CAbiPart &part : info.ParamParts)
        abiParams.push_back(part.Type);
  }
  semir::TypeId abiReturn =
      returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
  semir::TypeId abiType =
      Module.Types.addFunction(abiReturn, abiParams, varArg);

  semir::Function wrapper;
  wrapper.Name = Module.Names.add(exportName);
  wrapper.Type = abiType;
  wrapper.Link = semir::Linkage::External;
  wrapper.IsDeclaration = false;
  wrapper.IsExternal = true;
  semir::FunctionId wrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(wrapper);
  semir::Function &stored = Module.Functions[wrapperId.getRawEncoding()];
  for (size_t i = 0; i != abiParams.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, abiParams[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(i)));
    stored.ParamAttributes.emplace_back();
  }
  semir::BlockId blockId =
      Module.Blocks.add(Module.Names.add("entry"), wrapperId);
  stored.Blocks.push_back(blockId);

  auto addInstruction = [&](semir::Opcode opcode, semir::TypeId type,
                            llvm::ArrayRef<semir::ValueId> operands,
                            uint32_t extra0 = 0) {
    semir::InstId inst = Module.Insts.add(opcode, type, operands, NodeId());
    Module.Insts.getExtra(inst).Extra0 = extra0;
    Module.Blocks.addInstruction(blockId, inst);
    if (type.isValid() &&
        Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                               type, inst.getRawEncoding());
      return std::make_pair(inst, value);
    }
    return std::make_pair(inst, semir::ValueId());
  };
  auto integerConstant = [&](semir::TypeId type, uint64_t value) {
    semir::ConstantId constant = Module.Constants.addInteger(
        type, llvm::APInt(Module.Types.get(type).Data0, value));
    return Module.Values.add(semir::ValueKind::Constant, type,
                             constant.getRawEncoding());
  };
  auto makeAlloca = [&](semir::TypeId type, uint64_t alignment) {
    semir::TypeId pointer = Module.Types.addPointer(type, 0);
    auto result = addInstruction(semir::Opcode::Alloca, pointer, {},
                                 type.getRawEncoding());
    Module.Insts.getExtra(result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(alignment, 1));
    return result.second;
  };
  auto makeAggregateAlloca = [&](semir::TypeId logical, uint64_t alignment,
                                 uint64_t storageSize) {
    if (storageSize <= getTypeSize(logical))
      return makeAlloca(logical, std::max<uint64_t>(alignment, 8));
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId storage = Module.Types.addArray(byte, storageSize);
    return makeAlloca(storage, std::max<uint64_t>(alignment, 8));
  };
  auto store = [&](semir::ValueId value, semir::ValueId pointer) {
    addInstruction(semir::Opcode::Store, Module.VoidType, {value, pointer});
  };
  auto load = [&](semir::TypeId type, semir::ValueId pointer) {
    return addInstruction(semir::Opcode::Load, type, {pointer}).second;
  };
  semir::TypeId i8Type = Module.Types.addInteger(8);
  auto gep = [&](semir::ValueId pointer, uint64_t offset) {
    semir::ValueId index = integerConstant(Module.Types.addInteger(64), offset);
    semir::TypeId pointerType = Module.Types.addPointer(i8Type, 0);
    return addInstruction(semir::Opcode::GetElementPtr, pointerType,
                          {pointer, index}, i8Type.getRawEncoding())
        .second;
  };

  size_t abiIndex = 0;
  auto addAttribute = [&](size_t index, semir::AttributeKind kind,
                          llvm::StringRef name, semir::TypeId type,
                          uint64_t value) {
    if (index >= stored.ParamAttributes.size())
      return;
    semir::Attribute attribute;
    attribute.Kind = kind;
    attribute.Name = Module.Names.add(name);
    attribute.Type = type;
    attribute.Value = value;
    stored.ParamAttributes[index].push_back(Module.Attributes.add(attribute));
  };
  if (returnAbi.SRet) {
    addAttribute(abiIndex, semir::AttributeKind::Type, "sret", logicalReturn,
                 0);
    addAttribute(abiIndex, semir::AttributeKind::Integer, "align",
                 semir::TypeId(), returnAbi.Align);
    ++abiIndex;
  }
  for (const CAbiInfo &info : parameterAbi) {
    if (info.Aggregate && info.ByVal) {
      addAttribute(abiIndex, semir::AttributeKind::Type, "byval",
                   info.LogicalType, 0);
      addAttribute(abiIndex, semir::AttributeKind::Integer, "align",
                   semir::TypeId(), info.Align);
    }
    if (info.AlignStack)
      addAttribute(abiIndex, semir::AttributeKind::Integer, "alignstack",
                   semir::TypeId(), 8);
    if (!info.Aggregate) {
      semir::AttributeId extension =
          makeCAbiExtensionAttribute(info.LogicalType);
      if (extension.isValid() && abiIndex < stored.ParamAttributes.size())
        stored.ParamAttributes[abiIndex].push_back(extension);
    }
    abiIndex += info.Aggregate && !info.ByVal ? info.ParamParts.size() : 1;
  }
  if (!returnAbi.Aggregate) {
    semir::AttributeId extension =
        makeCAbiExtensionAttribute(returnAbi.LogicalType);
    if (extension.isValid())
      stored.ReturnAttributes.push_back(extension);
  }

  llvm::SmallVector<semir::ValueId, 8> callArguments;
  abiIndex = returnAbi.SRet ? 1 : 0;
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    const CAbiInfo &info = parameterAbi[i];
    if (!info.Aggregate) {
      callArguments.push_back(stored.Params[abiIndex++]);
      continue;
    }
    if (info.ByVal) {
      callArguments.push_back(load(info.LogicalType, stored.Params[abiIndex]));
      ++abiIndex;
      continue;
    }
    semir::ValueId memory =
        makeAggregateAlloca(info.LogicalType, info.Align, info.StorageSize);
    for (const CAbiPart &part : info.ParamParts) {
      semir::ValueId pointer =
          part.Offset == 0 ? memory : gep(memory, part.Offset);
      store(stored.Params[abiIndex++], pointer);
    }
    callArguments.push_back(load(info.LogicalType, memory));
  }

  semir::ValueId calleeValue = Module.Values.add(
      semir::ValueKind::Constant, sourceType,
      Module.Constants.addFunction(sourceType, sourceId).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> callOperands;
  callOperands.push_back(calleeValue);
  callOperands.append(callArguments.begin(), callArguments.end());
  auto call = addInstruction(semir::Opcode::Call, logicalReturn, callOperands);
  Module.Insts.getExtra(call.first).Extra0 = sourceType.getRawEncoding();
  Module.Insts.getExtra(call.first).Extra1 =
      static_cast<uint32_t>(callArguments.size());

  auto returnVoid = [&]() {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {});
  };
  if (returnAbi.SRet) {
    store(call.second, stored.Params[0]);
    returnVoid();
  } else if (returnAbi.Aggregate) {
    if (returnAbi.ReturnParts.empty()) {
      addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
    } else {
      semir::ValueId memory = makeAggregateAlloca(
          returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize);
      store(call.second, memory);
      if (returnAbi.ReturnParts.size() == 1) {
        const CAbiPart &part = returnAbi.ReturnParts[0];
        semir::ValueId pointer =
            part.Offset == 0 ? memory : gep(memory, part.Offset);
        semir::ValueId result = load(part.Type, pointer);
        addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
      } else {
        semir::ValueId aggregate = Module.Values.add(
            semir::ValueKind::Constant, returnAbi.AbiReturn,
            Module.Constants
                .addSimple(semir::ConstantKind::Poison, returnAbi.AbiReturn)
                .getRawEncoding());
        for (size_t index = 0; index != returnAbi.ReturnParts.size(); ++index) {
          const CAbiPart &part = returnAbi.ReturnParts[index];
          semir::ValueId pointer =
              part.Offset == 0 ? memory : gep(memory, part.Offset);
          semir::ValueId element = load(part.Type, pointer);
          aggregate =
              addInstruction(semir::Opcode::InsertValue, returnAbi.AbiReturn,
                             {aggregate, element}, static_cast<uint32_t>(index))
                  .second;
        }
        addInstruction(semir::Opcode::Ret, Module.VoidType, {aggregate});
      }
    }
  } else if (Module.Types.get(logicalReturn).Kind == semir::TypeKind::Void) {
    returnVoid();
  } else {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
  }
}

semir::FunctionId CImporter::Impl::createCAbiWrapper(
    semir::FunctionId realFunction, semir::TypeId realType,
    llvm::ArrayRef<semir::TypeId> logicalParams,
    llvm::ArrayRef<CAbiInfo> parameterAbi, CAbiInfo returnAbi,
    llvm::StringRef sourceName) {
  static unsigned wrapperCounter = 0;
  std::string wrapperName = "__pllvm_c_abi_" +
                            std::to_string(wrapperCounter++) + "_" +
                            sourceName.str();
  semir::Function wrapper;
  wrapper.Name = Module.Names.add(wrapperName);
  wrapper.Type =
      Module.Types.addFunction(returnAbi.LogicalType, logicalParams, false);
  wrapper.Link = semir::Linkage::Internal;
  semir::FunctionId wrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(wrapper);
  semir::Function &stored = Module.Functions[wrapperId.getRawEncoding()];
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    semir::ValueId value = Module.Values.add(
        semir::ValueKind::Argument, logicalParams[i], static_cast<uint32_t>(i));
    stored.Params.push_back(value);
    stored.ParamNames.push_back(Module.Names.add("arg" + std::to_string(i)));
    stored.ParamAttributes.emplace_back();
  }
  semir::BlockId blockId =
      Module.Blocks.add(Module.Names.add("entry"), wrapperId);
  stored.Blocks.push_back(blockId);

  auto addInstruction = [&](semir::Opcode opcode, semir::TypeId type,
                            llvm::ArrayRef<semir::ValueId> operands,
                            uint32_t extra0 = 0) {
    semir::InstId inst = Module.Insts.add(opcode, type, operands, NodeId());
    Module.Insts.getExtra(inst).Extra0 = extra0;
    Module.Blocks.addInstruction(blockId, inst);
    if (type.isValid() &&
        Module.Types.get(type).Kind != semir::TypeKind::Void) {
      semir::ValueId value = Module.Values.add(semir::ValueKind::Instruction,
                                               type, inst.getRawEncoding());
      return std::make_pair(inst, value);
    }
    return std::make_pair(inst, semir::ValueId());
  };
  auto integerConstant = [&](semir::TypeId type, uint64_t value) {
    semir::ConstantId constant = Module.Constants.addInteger(
        type, llvm::APInt(Module.Types.get(type).Data0, value));
    return Module.Values.add(semir::ValueKind::Constant, type,
                             constant.getRawEncoding());
  };
  auto makeAlloca = [&](semir::TypeId type, uint64_t alignment) {
    semir::TypeId pointer = Module.Types.addPointer(type, 0);
    auto result = addInstruction(semir::Opcode::Alloca, pointer, {},
                                 type.getRawEncoding());
    Module.Insts.getExtra(result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(alignment, 1));
    return result.second;
  };
  auto makeAggregateAlloca = [&](semir::TypeId logical, uint64_t alignment,
                                 uint64_t storageSize) {
    if (storageSize <= getTypeSize(logical))
      return makeAlloca(logical, std::max<uint64_t>(alignment, 8));
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId storage = Module.Types.addArray(byte, storageSize);
    return makeAlloca(storage, std::max<uint64_t>(alignment, 8));
  };
  auto store = [&](semir::ValueId value, semir::ValueId pointer) {
    addInstruction(semir::Opcode::Store, Module.VoidType, {value, pointer});
  };
  auto load = [&](semir::TypeId type, semir::ValueId pointer) {
    return addInstruction(semir::Opcode::Load, type, {pointer}).second;
  };
  semir::TypeId i8 = Module.Types.addInteger(8);
  auto gep = [&](semir::ValueId pointer, uint64_t offset) {
    semir::ValueId index = integerConstant(Module.Types.addInteger(64), offset);
    semir::TypeId pointerType = Module.Types.addPointer(i8, 0);
    return addInstruction(semir::Opcode::GetElementPtr, pointerType,
                          {pointer, index}, i8.getRawEncoding())
        .second;
  };

  llvm::SmallVector<semir::ValueId, 8> callArguments;
  if (returnAbi.SRet)
    callArguments.push_back(makeAggregateAlloca(
        returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize));
  for (size_t i = 0; i != logicalParams.size(); ++i) {
    const CAbiInfo &abi = parameterAbi[i];
    if (!abi.Aggregate) {
      callArguments.push_back(stored.Params[i]);
      continue;
    }
    semir::ValueId memory =
        makeAggregateAlloca(abi.LogicalType, abi.Align, abi.StorageSize);
    store(stored.Params[i], memory);
    if (abi.ByVal) {
      callArguments.push_back(memory);
      continue;
    }
    for (const CAbiPart &part : abi.ParamParts) {
      semir::ValueId pointer =
          part.Offset == 0 ? memory : gep(memory, part.Offset);
      callArguments.push_back(load(part.Type, pointer));
    }
  }

  semir::Function &real = Module.Functions[realFunction.getRawEncoding()];
  semir::ValueId calleeValue = Module.Values.add(
      semir::ValueKind::Constant, real.Type,
      Module.Constants.addFunction(real.Type, realFunction).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> callOperands;
  callOperands.push_back(calleeValue);
  callOperands.append(callArguments.begin(), callArguments.end());
  semir::TypeId callReturn =
      returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
  auto call = addInstruction(semir::Opcode::Call, callReturn, callOperands);
  Module.Insts.getExtra(call.first).Extra0 = realType.getRawEncoding();
  Module.Insts.getExtra(call.first).Extra1 =
      static_cast<uint32_t>(callArguments.size());

  if (returnAbi.SRet) {
    semir::ValueId result = load(returnAbi.LogicalType, callArguments[0]);
    addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
  } else if (returnAbi.Aggregate) {
    if (returnAbi.ReturnParts.empty()) {
      addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
    } else {
      semir::ValueId memory = makeAggregateAlloca(
          returnAbi.LogicalType, returnAbi.Align, returnAbi.StorageSize);
      if (returnAbi.ReturnParts.size() == 1) {
        const CAbiPart &part = returnAbi.ReturnParts[0];
        semir::ValueId pointer =
            part.Offset == 0 ? memory : gep(memory, part.Offset);
        store(call.second, pointer);
      } else {
        for (size_t index = 0; index != returnAbi.ReturnParts.size(); ++index) {
          const CAbiPart &part = returnAbi.ReturnParts[index];
          semir::ValueId value =
              addInstruction(semir::Opcode::ExtractValue, part.Type,
                             {call.second}, static_cast<uint32_t>(index))
                  .second;
          semir::ValueId pointer =
              part.Offset == 0 ? memory : gep(memory, part.Offset);
          store(value, pointer);
        }
      }
      semir::ValueId result = load(returnAbi.LogicalType, memory);
      addInstruction(semir::Opcode::Ret, Module.VoidType, {result});
    }
  } else if (Module.Types.get(returnAbi.LogicalType).Kind ==
             semir::TypeKind::Void) {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {});
  } else {
    addInstruction(semir::Opcode::Ret, Module.VoidType, {call.second});
  }
  Hooks.addFunction(sourceName, wrapperId);
  return wrapperId;
}

void CImporter::Impl::importCRecord(CXCursor cursor,
                                    llvm::StringRef nameSpace) {
  CXType type = clang_getCursorType(cursor);
  CXString spelling = clang_getTypeSpelling(type);
  std::string key = CRecordNamespace + ":" + clang_getCString(spelling);
  clang_disposeString(spelling);
  std::string name = [&] {
    CXString value = clang_getCursorSpelling(cursor);
    std::string result = clang_getCString(value);
    clang_disposeString(value);
    return result;
  }();
  if (name.empty())
    return;
  auto existing = CRecordTypes.find(key);
  semir::TypeId named;
  if (existing == CRecordTypes.end()) {
    std::string qualifiedName = nameSpace.str() + "." + name;
    semir::NameId qualified = Module.Names.add(qualifiedName);
    named = Module.Types.addNamedStruct(qualified);
    CRecordTypes[key] = named;
  } else {
    named = existing->second;
  }
  Hooks.addNamedType(nameSpace.str() + "." + name, named);
  if (!clang_isCursorDefinition(cursor)) {
    if (existing == CRecordTypes.end())
      Module.Types.setStructOpaque(named, true);
    return;
  }
  if (FilledCRecordTypes.contains(named.getRawEncoding()))
    return;
  FilledCRecordTypes.insert(named.getRawEncoding());

  CRecordLayout layout = buildCRecordLayout(clang_getCursorType(cursor));
  Module.Types.setStructBody(named, layout.Fields, layout.Packed);
  Module.Types.setStructOpaque(named, false);
}

void CImporter::Impl::importCEnum(CXCursor cursor, llvm::StringRef nameSpace) {
  CXType underlying = clang_getEnumDeclIntegerType(cursor);
  semir::TypeId type = underlying.kind == CXType_Invalid
                           ? Module.Types.addInteger(32)
                           : convertCType(underlying);
  CXString spelling = clang_getTypeSpelling(clang_getCursorType(cursor));
  std::string key = CRecordNamespace + ":" + clang_getCString(spelling);
  clang_disposeString(spelling);
  CRecordTypes[key] = type;
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (!name.empty())
    Hooks.addNamedType(nameSpace.str() + "." + name, type);

  struct Context {
    CImporter::Impl *Self;
    llvm::StringRef NameSpace;
    semir::TypeId Type;
  } context{this, nameSpace, type};
  auto visitor = [](CXCursor constant, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    if (clang_getCursorKind(constant) != CXCursor_EnumConstantDecl)
      return CXChildVisit_Continue;
    CXString spelling = clang_getCursorSpelling(constant);
    std::string name = clang_getCString(spelling);
    clang_disposeString(spelling);
    if (name.empty())
      return CXChildVisit_Continue;
    int64_t value = clang_getEnumConstantDeclValue(constant);
    unsigned bits = context.Self->Module.Types.get(context.Type).Data0;
    semir::ConstantId id = context.Self->Module.Constants.addInteger(
        context.Type, llvm::APInt(bits, static_cast<uint64_t>(value), true));
    context.Self->Hooks.addConstant(context.NameSpace.str() + "." + name,
                                    context.Type, id);
    return CXChildVisit_Continue;
  };
  clang_visitChildren(cursor, visitor, &context);
}

void CImporter::Impl::importCTypedef(CXCursor cursor,
                                     llvm::StringRef nameSpace) {
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  CXType underlying = clang_getTypedefDeclUnderlyingType(cursor);
  semir::TypeId type = convertCType(underlying);
  Hooks.addNamedType(nameSpace.str() + "." + name, type);
  CXString spelling = clang_getTypeSpelling(clang_getCursorType(cursor));
  CRecordTypes[CRecordNamespace + ":" + clang_getCString(spelling)] = type;
  clang_disposeString(spelling);
}

void CImporter::Impl::importCVar(CXCursor cursor, llvm::StringRef nameSpace) {
  if (!clang_Cursor_hasVarDeclGlobalStorage(cursor))
    return;
  CXLinkageKind linkage = clang_getCursorLinkage(cursor);
  if (linkage == CXLinkage_Internal || linkage == CXLinkage_NoLinkage)
    return;
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  std::string qualified = nameSpace.str() + "." + name;
  if (Hooks.hasGlobal(qualified))
    return;
  CXType type = clang_getCursorType(cursor);
  semir::Global global;
  global.Name = Module.Names.add(name);
  global.Type = convertCType(type);
  global.Link = semir::Linkage::External;
  global.IsDeclaration = true;
  global.IsConstant = clang_isConstQualifiedType(type) != 0;
  semir::GlobalId id(static_cast<uint32_t>(Module.Globals.size()));
  Module.Globals.push_back(global);
  Hooks.addGlobal(qualified, id);
}

void CImporter::Impl::importCMacro(CXTranslationUnit unit, CXCursor cursor,
                                   llvm::StringRef nameSpace) {
  CXString nameValue = clang_getCursorSpelling(cursor);
  std::string name = clang_getCString(nameValue);
  clang_disposeString(nameValue);
  if (name.empty())
    return;
  std::string qualified = nameSpace.str() + "." + name;
  if (clang_Cursor_isMacroFunctionLike(cursor)) {
    SkippedMacros.insert(qualified);
    return;
  }
  if (Hooks.hasConstant(qualified))
    return;
  CXSourceRange range = clang_getCursorExtent(cursor);
  CXToken *tokens = nullptr;
  unsigned count = 0;
  clang_tokenize(unit, range, &tokens, &count);
  if (!tokens || count < 2) {
    if (tokens)
      clang_disposeTokens(unit, tokens, count);
    SkippedMacros.insert(qualified);
    if (!llvm::StringRef(name).starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {qualified});
    return;
  }
  llvm::SmallVector<std::string, 8> spellings;
  for (unsigned i = 1; i < count; ++i) {
    CXString spelling = clang_getTokenSpelling(unit, tokens[i]);
    spellings.push_back(clang_getCString(spelling));
    clang_disposeString(spelling);
  }
  clang_disposeTokens(unit, tokens, count);

  if (spellings.size() == 1 &&
      llvm::StringRef(spellings[0]).starts_with("\"")) {
    std::string bytes = decodeCStringLiteral(spellings[0]);
    bytes.push_back('\0');
    semir::TypeId byte = Module.Types.addInteger(8);
    semir::TypeId type = Module.Types.addArray(byte, bytes.size());
    semir::ConstantId value = Module.Constants.addString(type, bytes);
    Hooks.addConstant(qualified, type, value);
    return;
  }

  size_t position = 0;
  std::function<std::optional<int64_t>()> parseExpression;
  std::function<std::optional<int64_t>()> parsePrimary;
  std::function<std::optional<int64_t>()> parseUnary;
  parsePrimary = [&]() -> std::optional<int64_t> {
    if (position >= spellings.size())
      return std::nullopt;
    const std::string &text = spellings[position];
    if (text == "(") {
      ++position;
      auto value = parseExpression();
      if (!value || position >= spellings.size() || spellings[position] != ")")
        return std::nullopt;
      ++position;
      return value;
    }
    if (llvm::StringRef(text).starts_with("'") &&
        llvm::StringRef(text).ends_with("'")) {
      ++position;
      std::string decoded = decodeCStringLiteral(text);
      if (decoded.empty())
        return std::nullopt;
      return static_cast<int64_t>(static_cast<unsigned char>(decoded.front()));
    }
    bool identifierStart = (text[0] >= 'a' && text[0] <= 'z') ||
                           (text[0] >= 'A' && text[0] <= 'Z') || text[0] == '_';
    if (identifierStart) {
      auto it = CMacroIntegers.find(text);
      if (it == CMacroIntegers.end())
        return std::nullopt;
      ++position;
      return it->second;
    }
    std::string number = text;
    while (!number.empty() && (number.back() == 'u' || number.back() == 'U' ||
                               number.back() == 'l' || number.back() == 'L'))
      number.pop_back();
    uint64_t value = 0;
    if (number.empty() || llvm::StringRef(number).getAsInteger(0, value))
      return std::nullopt;
    ++position;
    return static_cast<int64_t>(value);
  };
  parseUnary = [&]() -> std::optional<int64_t> {
    if (position < spellings.size()) {
      const std::string &text = spellings[position];
      if (text == "-" || text == "+" || text == "~" || text == "!") {
        ++position;
        auto value = parseUnary();
        if (!value)
          return std::nullopt;
        if (text == "-")
          return -*value;
        if (text == "+")
          return *value;
        if (text == "~")
          return ~*value;
        return *value == 0 ? 1 : 0;
      }
    }
    return parsePrimary();
  };
  std::function<std::optional<int64_t>(int)> binary;
  binary = [&](int minPrecedence) -> std::optional<int64_t> {
    auto lhs = parseUnary();
    if (!lhs)
      return std::nullopt;
    while (position < spellings.size()) {
      const std::string &op = spellings[position];
      int precedence = 0;
      if (op == "*" || op == "/" || op == "%")
        precedence = 5;
      else if (op == "+" || op == "-")
        precedence = 4;
      else if (op == "<<" || op == ">>")
        precedence = 3;
      else if (op == "&")
        precedence = 2;
      else if (op == "^")
        precedence = 1;
      else if (op == "|")
        precedence = 0;
      else
        break;
      if (precedence < minPrecedence)
        break;
      ++position;
      auto rhs = binary(precedence + 1);
      if (!rhs)
        return std::nullopt;
      if (op == "*")
        *lhs *= *rhs;
      else if (op == "/") {
        if (*rhs == 0)
          return std::nullopt;
        *lhs /= *rhs;
      } else if (op == "%") {
        if (*rhs == 0)
          return std::nullopt;
        *lhs %= *rhs;
      } else if (op == "+")
        *lhs += *rhs;
      else if (op == "-")
        *lhs -= *rhs;
      else if (op == "<<")
        *lhs <<= *rhs;
      else if (op == ">>")
        *lhs >>= *rhs;
      else if (op == "&")
        *lhs &= *rhs;
      else if (op == "^")
        *lhs ^= *rhs;
      else if (op == "|")
        *lhs |= *rhs;
    }
    return lhs;
  };
  parseExpression = [&]() -> std::optional<int64_t> { return binary(0); };
  auto value = parseExpression();
  if (!value || position != spellings.size()) {
    SkippedMacros.insert(qualified);
    if (!llvm::StringRef(name).starts_with("__"))
      Diagnostics.report(DiagnosticID::warn_c_macro_skipped, SourceLocation(),
                         {qualified});
    return;
  }
  CMacroIntegers[name] = *value;
  semir::TypeId type = Module.Types.addInteger(
      *value >= -2147483648LL && *value <= 2147483647LL ? 32 : 64);
  semir::ConstantId id = Module.Constants.addInteger(
      type, llvm::APInt(Module.Types.get(type).Data0,
                        static_cast<uint64_t>(*value), true));
  Hooks.addConstant(qualified, type, id);
}

void CImporter::Impl::importCDeclarations(CXTranslationUnit unit,
                                          llvm::StringRef nameSpace,
                                          llvm::StringRef headerPath) {
  struct Context {
    CImporter::Impl *Self;
    CXTranslationUnit Unit;
    llvm::StringRef NameSpace;
    llvm::StringRef Header;
  } context{this, unit, nameSpace, headerPath};
  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    Context &context = *static_cast<Context *>(data);
    switch (clang_getCursorKind(cursor)) {
    case CXCursor_StructDecl:
    case CXCursor_UnionDecl:
      context.Self->importCRecord(cursor, context.NameSpace);
      break;
    case CXCursor_EnumDecl:
      context.Self->importCEnum(cursor, context.NameSpace);
      break;
    case CXCursor_TypedefDecl:
      context.Self->importCTypedef(cursor, context.NameSpace);
      break;
    case CXCursor_VarDecl:
      context.Self->importCVar(cursor, context.NameSpace);
      break;
    case CXCursor_MacroDefinition:
      context.Self->importCMacro(context.Unit, cursor, context.NameSpace);
      break;
    default:
      break;
    }
    return CXChildVisit_Continue;
  };
  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);
}

void CImporter::Impl::importCHeaders(llvm::ArrayRef<std::string> headers,
                                     llvm::StringRef nameSpace) {
  if (headers.empty())
    return;
  auto resolveHeader = [&](llvm::StringRef header) {
    llvm::SmallString<256> headerPath(header);
    if (llvm::sys::path::is_absolute(headerPath))
      return llvm::SmallString<256>(headerPath);
    llvm::SmallVector<llvm::StringRef, 16> directories;
    directories.push_back(Options.SourceDirectory);
    for (const std::string &path : Options.IncludePaths)
      directories.push_back(path);
    for (const std::string &path : Options.SystemIncludePaths)
      directories.push_back(path);
    directories.push_back("/usr/local/include");
    directories.push_back("/usr/include/x86_64-linux-gnu");
    directories.push_back("/usr/include");
    for (llvm::StringRef directory : directories) {
      if (directory.empty())
        continue;
      llvm::SmallString<256> candidate(directory);
      llvm::sys::path::append(candidate, header);
      if (llvm::sys::fs::exists(candidate))
        return llvm::SmallString<256>(candidate);
    }
    return llvm::SmallString<256>(header);
  };
  llvm::SmallVector<llvm::SmallString<256>, 0> resolved;
  for (const std::string &header : headers)
    resolved.push_back(resolveHeader(header));
  llvm::SmallString<256> headerPath =
      resolved.size() == 1 ? resolved.front() : resolved.front();
  std::string headerText = headers.front();
  for (size_t i = 1; i != headers.size(); ++i)
    headerText += ", " + headers[i];

  CXIndex index = clang_createIndex(0, 0);
  llvm::SmallVector<std::string, 8> argumentStorage;
  argumentStorage.push_back("-x");
  argumentStorage.push_back("c-header");
  std::string targetTriple = Options.TargetTriple;
  if (targetTriple.empty())
    targetTriple = llvm::sys::getDefaultTargetTriple();
  argumentStorage.push_back("-target");
  argumentStorage.push_back(targetTriple);
  for (const std::string &path : Options.IncludePaths)
    argumentStorage.push_back("-I" + path);
  for (const std::string &path : Options.SystemIncludePaths)
    argumentStorage.push_back("-isystem" + path);
  argumentStorage.push_back("-isystem/usr/local/include");
  argumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  argumentStorage.push_back("-isystem/usr/include");
  for (const std::string &define : Options.Defines)
    argumentStorage.push_back("-D" + define);
  if (!Options.Standard.empty())
    argumentStorage.push_back("-std=" + Options.Standard);
  llvm::SmallVector<const char *, 16> arguments;
  for (const std::string &argument : argumentStorage)
    arguments.push_back(argument.c_str());

  uint64_t cacheKey = 1469598103934665603ull;
  auto mix = [&](llvm::StringRef value) {
    cacheKey ^= value.size();
    cacheKey *= 1099511628211ull;
    for (char c : value) {
      cacheKey ^= static_cast<unsigned char>(c);
      cacheKey *= 1099511628211ull;
    }
  };
  mix("pllvm.importC.v2");
  mix(pllvm::version());
  {
    CXString version = clang_getClangVersion();
    mix(clang_getCString(version));
    clang_disposeString(version);
  }
  mix(std::to_string(resolved.size()));
  for (const llvm::SmallString<256> &path : resolved) {
    mix(path);
    auto headerBuffer = llvm::MemoryBuffer::getFile(path);
    if (headerBuffer)
      mix((*headerBuffer)->getBuffer());
  }
  for (const std::string &argument : argumentStorage)
    mix(argument);

  llvm::SmallString<256> cachePath;
  llvm::SmallString<256> umbrellaPath;
  bool removeUmbrella = false;
  std::string umbrellaSource;
  llvm::SmallString<256> parsePath = headerPath;
  if (resolved.size() > 1) {
    umbrellaSource = "";
    for (const llvm::SmallString<256> &path : resolved) {
      umbrellaSource += "#include \"";
      llvm::SmallString<256> slashed(path);
      llvm::sys::path::native(slashed, llvm::sys::path::Style::posix);
      umbrellaSource += slashed.str().str();
      umbrellaSource += "\"\n";
    }
  }
  if (!Options.CacheDir.empty()) {
    cachePath = Options.CacheDir;
    llvm::sys::path::append(cachePath, "importC");
    llvm::sys::fs::create_directories(cachePath);
    llvm::sys::path::append(cachePath, llvm::utohexstr(cacheKey) + ".pch");
    if (!umbrellaSource.empty()) {
      umbrellaPath = cachePath;
      llvm::sys::path::replace_extension(umbrellaPath, ".h");
      std::error_code ec;
      llvm::raw_fd_ostream stream(umbrellaPath, ec, llvm::sys::fs::OF_None);
      if (!ec)
        stream << umbrellaSource;
      else
        llvm::consumeError(llvm::errorCodeToError(ec));
      parsePath = umbrellaPath;
    }
  } else if (!umbrellaSource.empty()) {
    int fd = -1;
    if (!llvm::sys::fs::createTemporaryFile("pllvm-importc", "h", fd,
                                            umbrellaPath)) {
      llvm::raw_fd_ostream stream(fd, true);
      stream << umbrellaSource;
      removeUmbrella = true;
      parsePath = umbrellaPath;
    }
  }

  llvm::SmallString<256> dependencyPath(cachePath);
  dependencyPath += ".deps";

  struct HeaderDependency {
    std::string Path;
    uint64_t Hash = 0;
  };
  auto collectDependencies = [](CXTranslationUnit unit) {
    llvm::SmallVector<HeaderDependency, 16> dependencies;
    auto visitor = [](CXFile file, CXSourceLocation *, unsigned,
                      CXClientData data) {
      auto *dependencies =
          static_cast<llvm::SmallVectorImpl<HeaderDependency> *>(data);
      CXString name = clang_getFileName(file);
      llvm::StringRef path = clang_getCString(name);
      if (!path.empty()) {
        std::string owned = path.str();
        if (auto buffer = llvm::MemoryBuffer::getFile(owned))
          dependencies->push_back(
              {owned, hashHeaderContents((*buffer)->getBuffer())});
      }
      clang_disposeString(name);
    };
    clang_getInclusions(unit, visitor, &dependencies);
    llvm::sort(dependencies,
               [](const HeaderDependency &a, const HeaderDependency &b) {
                 return a.Path < b.Path;
               });
    dependencies.erase(
        std::unique(dependencies.begin(), dependencies.end(),
                    [](const HeaderDependency &a, const HeaderDependency &b) {
                      return a.Path == b.Path;
                    }),
        dependencies.end());
    return dependencies;
  };
  auto dependenciesMatch = [&]() {
    auto buffer = llvm::MemoryBuffer::getFile(dependencyPath);
    if (!buffer)
      return false;
    llvm::SmallVector<llvm::StringRef, 32> lines;
    (*buffer)->getBuffer().split(lines, '\n');
    if (lines.empty() || lines.front() != "pllvm.importC.deps.v1")
      return false;
    for (llvm::StringRef line : llvm::ArrayRef(lines).drop_front()) {
      line = line.rtrim();
      if (line.empty())
        continue;
      auto separator = line.find('\t');
      if (separator == llvm::StringRef::npos)
        return false;
      uint64_t expected = 0;
      if (line.take_front(separator).getAsInteger(16, expected))
        return false;
      auto file = llvm::MemoryBuffer::getFile(line.drop_front(separator + 1));
      if (!file || hashHeaderContents((*file)->getBuffer()) != expected)
        return false;
    }
    return true;
  };

  CXTranslationUnit unit = nullptr;
  bool cacheHit = false;
  if (!cachePath.empty() && llvm::sys::fs::exists(cachePath) &&
      llvm::sys::fs::exists(dependencyPath)) {
    unit = clang_createTranslationUnit(index, cachePath.c_str());
    if (unit && !dependenciesMatch()) {
      clang_disposeTranslationUnit(unit);
      unit = nullptr;
    }
    if (unit) {
      cacheHit = true;
      if (Options.Verbose)
        llvm::errs() << "pllvm: importC cache hit for '" << headerText << "'\n";
    }
  }
  if (!unit) {
    unit = clang_parseTranslationUnit(
        index, parsePath.c_str(), arguments.data(),
        static_cast<int>(arguments.size()), nullptr, 0,
        CXTranslationUnit_DetailedPreprocessingRecord);
    if (Options.Verbose && !cachePath.empty())
      llvm::errs() << "pllvm: importC cache miss for '" << headerText << "'\n";
  }
  if (!unit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot parse C header '" + headerText + "'"});
    clang_disposeIndex(index);
    return;
  }

  CRecordNamespace = nameSpace.str();
  importCDeclarations(unit, nameSpace, headerText);

  struct ImportContext {
    CImporter::Impl *Self;
    llvm::StringRef NameSpace;
  } context{this, nameSpace};

  auto visitor = [](CXCursor cursor, CXCursor, CXClientData data) {
    ImportContext &context = *static_cast<ImportContext *>(data);
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl)
      return CXChildVisit_Continue;
    CXLinkageKind linkage = clang_getCursorLinkage(cursor);
    if (linkage == CXLinkage_Internal || linkage == CXLinkage_NoLinkage)
      return CXChildVisit_Continue;
    CXString name = clang_getCursorSpelling(cursor);
    std::string functionName = clang_getCString(name);
    clang_disposeString(name);
    if (functionName.empty())
      return CXChildVisit_Continue;

    CXType functionType = clang_getCursorType(cursor);
    int argumentCount = clang_getNumArgTypes(functionType);
    bool varArg = clang_isFunctionTypeVariadic(functionType) != 0;
    CAbiInfo returnAbi = context.Self->classifyCAggregate(
        clang_getResultType(functionType), true);
    llvm::SmallVector<CAbiInfo, 0> parameterAbi;
    llvm::SmallVector<semir::TypeId, 0> logicalParams;
    bool aggregate = returnAbi.Aggregate;
    bool supported = returnAbi.Supported;
    for (int i = 0; i < argumentCount; ++i) {
      CAbiInfo info = context.Self->classifyCAggregate(
          clang_getArgType(functionType, i), false);
      aggregate |= info.Aggregate;
      supported &= info.Supported;
      logicalParams.push_back(info.LogicalType);
      parameterAbi.push_back(info);
    }
    if (!supported || (aggregate && varArg)) {
      context.Self->Diagnostics.report(
          DiagnosticID::warn_unused, SourceLocation(),
          {"skipping C function '" + functionName +
           "': unsupported or variadic aggregate ABI"});
      return CXChildVisit_Continue;
    }
    std::string sourceName = functionName;
    std::string qualifiedName =
        context.NameSpace.empty()
            ? sourceName
            : (context.NameSpace + "." + sourceName).str();
    if (context.Self->Hooks.hasFunction(qualifiedName))
      return CXChildVisit_Continue;

    llvm::SmallVector<semir::TypeId, 0> abiParams;
    if (returnAbi.SRet)
      abiParams.push_back(
          context.Self->Module.Types.addPointer(returnAbi.LogicalType, 0));
    for (const CAbiInfo &info : parameterAbi) {
      if (!info.Aggregate)
        abiParams.push_back(info.LogicalType);
      else if (info.ByVal)
        abiParams.push_back(
            context.Self->Module.Types.addPointer(info.LogicalType, 0));
      else
        for (const CAbiPart &part : info.ParamParts)
          abiParams.push_back(part.Type);
    }
    semir::TypeId abiReturn =
        returnAbi.Aggregate ? returnAbi.AbiReturn : returnAbi.LogicalType;
    semir::TypeId realType =
        context.Self->Module.Types.addFunction(abiReturn, abiParams, varArg);

    semir::Function real;
    real.Name = context.Self->Module.Names.add(functionName);
    real.Type = realType;
    real.IsDeclaration = true;
    real.IsExternal = true;
    semir::FunctionId realId(
        static_cast<uint32_t>(context.Self->Module.Functions.size()));
    context.Self->Module.Functions.push_back(real);
    semir::Function &storedReal =
        context.Self->Module.Functions[realId.getRawEncoding()];
    storedReal.ParamAttributes.resize(abiParams.size());
    size_t abiIndex = 0;
    auto addAttr = [&](size_t index, semir::Attribute attribute) {
      if (index < storedReal.ParamAttributes.size())
        storedReal.ParamAttributes[index].push_back(
            context.Self->Module.Attributes.add(attribute));
    };
    if (returnAbi.SRet) {
      semir::Attribute sret;
      sret.Kind = semir::AttributeKind::Type;
      sret.Name = context.Self->Module.Names.add("sret");
      sret.Type = returnAbi.LogicalType;
      addAttr(abiIndex, sret);
      semir::Attribute align;
      align.Kind = semir::AttributeKind::Integer;
      align.Name = context.Self->Module.Names.add("align");
      align.Value = returnAbi.Align;
      addAttr(abiIndex, align);
      ++abiIndex;
    }
    for (size_t i = 0; i != parameterAbi.size(); ++i) {
      const CAbiInfo &info = parameterAbi[i];
      if (info.Aggregate && info.ByVal) {
        semir::Attribute byval;
        byval.Kind = semir::AttributeKind::Type;
        byval.Name = context.Self->Module.Names.add("byval");
        byval.Type = info.LogicalType;
        addAttr(abiIndex, byval);
        semir::Attribute align;
        align.Kind = semir::AttributeKind::Integer;
        align.Name = context.Self->Module.Names.add("align");
        align.Value = info.Align;
        addAttr(abiIndex, align);
      }
      if (info.AlignStack) {
        semir::Attribute alignStack;
        alignStack.Kind = semir::AttributeKind::Integer;
        alignStack.Name = context.Self->Module.Names.add("alignstack");
        alignStack.Value = 8;
        addAttr(abiIndex, alignStack);
      }
      if (info.Aggregate && !info.ByVal)
        abiIndex += info.ParamParts.size();
      else
        ++abiIndex;
    }

    if (!returnAbi.Aggregate) {
      semir::AttributeId extension =
          context.Self->makeCImportExtensionAttribute(
              clang_getResultType(functionType), false);
      if (extension.isValid())
        storedReal.ReturnAttributes.push_back(extension);
    }
    size_t extensionIndex = returnAbi.SRet ? 1 : 0;
    for (int i = 0; i != argumentCount; ++i) {
      const CAbiInfo &info = parameterAbi[i];
      if (!info.Aggregate) {
        semir::AttributeId extension =
            context.Self->makeCImportExtensionAttribute(
                clang_getArgType(functionType, i), true);
        if (extension.isValid() &&
            extensionIndex < storedReal.ParamAttributes.size())
          storedReal.ParamAttributes[extensionIndex].push_back(extension);
        ++extensionIndex;
      } else if (info.ByVal) {
        ++extensionIndex;
      } else {
        extensionIndex += info.ParamParts.size();
      }
    }
    context.Self->Hooks.applyFunctionDefaults(storedReal);
    semir::FunctionId exposed = realId;
    if (aggregate)
      exposed = context.Self->createCAbiWrapper(
          realId, realType, logicalParams, parameterAbi, returnAbi, sourceName);
    else if (!context.Self->Hooks.hasFunction(sourceName))
      context.Self->Hooks.addFunction(sourceName, realId);
    if (!context.NameSpace.empty())
      context.Self->Hooks.addFunction(qualifiedName, exposed);
    return CXChildVisit_Continue;
  };

  clang_visitChildren(clang_getTranslationUnitCursor(unit), visitor, &context);
  CRecordNamespace.clear();
  bool hadError = false;
  unsigned diagnostics = clang_getNumDiagnostics(unit);
  for (unsigned i = 0; i < diagnostics; ++i) {
    CXDiagnostic diagnostic = clang_getDiagnostic(unit, i);
    if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      hadError = true;
      CXString message = clang_getDiagnosticSpelling(diagnostic);
      Diagnostics.report(
          DiagnosticID::err_c_abi, SourceLocation(),
          {std::string("C header: ") + clang_getCString(message)});
      clang_disposeString(message);
    }
    clang_disposeDiagnostic(diagnostic);
  }
  if (!cacheHit && !hadError && !cachePath.empty()) {
    int saved = clang_saveTranslationUnit(unit, cachePath.c_str(),
                                          clang_defaultSaveOptions(unit));
    if (saved != CXError_Success && Options.Verbose)
      llvm::errs() << "pllvm: cannot write importC cache for '" << headerText
                   << "'\n";
    if (saved == CXError_Success) {
      std::error_code error;
      llvm::raw_fd_ostream stream(dependencyPath, error);
      if (!error) {
        stream << "pllvm.importC.deps.v1\n";
        for (const HeaderDependency &dependency : collectDependencies(unit))
          stream << llvm::utohexstr(dependency.Hash) << '\t' << dependency.Path
                 << '\n';
      }
    }
  }
  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
  if (removeUmbrella)
    llvm::sys::fs::remove(umbrellaPath);
}

uint64_t CImporter::headerSetFingerprint(const CImportOptions &options,
                                         llvm::ArrayRef<std::string> headers) {
  if (headers.empty())
    return 0;
  auto resolveHeader = [&](llvm::StringRef header) {
    llvm::SmallString<256> headerPath(header);
    if (llvm::sys::path::is_absolute(headerPath))
      return llvm::SmallString<256>(headerPath);
    llvm::SmallVector<llvm::StringRef, 16> directories;
    directories.push_back(options.SourceDirectory);
    for (const std::string &path : options.IncludePaths)
      directories.push_back(path);
    for (const std::string &path : options.SystemIncludePaths)
      directories.push_back(path);
    directories.push_back("/usr/local/include");
    directories.push_back("/usr/include/x86_64-linux-gnu");
    directories.push_back("/usr/include");
    for (llvm::StringRef directory : directories) {
      if (directory.empty())
        continue;
      llvm::SmallString<256> candidate(directory);
      llvm::sys::path::append(candidate, header);
      if (llvm::sys::fs::exists(candidate))
        return llvm::SmallString<256>(candidate);
    }
    return llvm::SmallString<256>(header);
  };
  llvm::SmallVector<llvm::SmallString<256>, 0> resolved;
  for (const std::string &header : headers)
    resolved.push_back(resolveHeader(header));

  llvm::SmallVector<std::string, 8> argumentStorage;
  argumentStorage.push_back("-x");
  argumentStorage.push_back("c-header");
  std::string targetTriple = options.TargetTriple;
  if (targetTriple.empty())
    targetTriple = llvm::sys::getDefaultTargetTriple();
  argumentStorage.push_back("-target");
  argumentStorage.push_back(targetTriple);
  for (const std::string &path : options.IncludePaths)
    argumentStorage.push_back("-I" + path);
  for (const std::string &path : options.SystemIncludePaths)
    argumentStorage.push_back("-isystem" + path);
  argumentStorage.push_back("-isystem/usr/local/include");
  argumentStorage.push_back("-isystem/usr/include/x86_64-linux-gnu");
  argumentStorage.push_back("-isystem/usr/include");
  for (const std::string &define : options.Defines)
    argumentStorage.push_back("-D" + define);
  if (!options.Standard.empty())
    argumentStorage.push_back("-std=" + options.Standard);
  llvm::SmallVector<const char *, 16> arguments;
  for (const std::string &argument : argumentStorage)
    arguments.push_back(argument.c_str());

  llvm::SmallString<256> umbrellaPath;
  bool removeUmbrella = false;
  std::string umbrellaSource;
  for (const llvm::SmallString<256> &path : resolved) {
    umbrellaSource += "#include \"";
    llvm::SmallString<256> slashed(path);
    llvm::sys::path::native(slashed, llvm::sys::path::Style::posix);
    umbrellaSource += slashed.str().str();
    umbrellaSource += "\"\n";
  }
  int fd = -1;
  if (llvm::sys::fs::createTemporaryFile("pllvm-importc-fp", "h", fd,
                                         umbrellaPath))
    return 0;
  {
    llvm::raw_fd_ostream stream(fd, true);
    stream << umbrellaSource;
  }
  removeUmbrella = true;
  CXIndex index = clang_createIndex(0, 0);
  CXTranslationUnit unit =
      clang_parseTranslationUnit(index, umbrellaPath.c_str(), arguments.data(),
                                 static_cast<int>(arguments.size()), nullptr, 0,
                                 CXTranslationUnit_DetailedPreprocessingRecord);
  if (!unit) {
    clang_disposeIndex(index);
    llvm::sys::fs::remove(umbrellaPath);
    return 0;
  }
  uint64_t hash = 1469598103934665603ull;
  auto mix = [&](llvm::StringRef value) {
    hash ^= value.size();
    hash *= 1099511628211ull;
    for (char c : value) {
      hash ^= static_cast<unsigned char>(c);
      hash *= 1099511628211ull;
    }
  };
  struct Dependency {
    std::string Path;
    uint64_t Hash;
  };
  llvm::SmallVector<Dependency, 32> dependencies;
  auto visitor = [](CXFile file, CXSourceLocation *, unsigned,
                    CXClientData data) {
    auto &dependencies =
        *static_cast<llvm::SmallVectorImpl<Dependency> *>(data);
    CXString name = clang_getFileName(file);
    llvm::StringRef path = clang_getCString(name);
    if (!path.empty()) {
      std::string owned = path.str();
      if (auto buffer = llvm::MemoryBuffer::getFile(owned))
        dependencies.push_back(
            {owned, hashHeaderContents((*buffer)->getBuffer())});
    }
    clang_disposeString(name);
  };
  clang_getInclusions(unit, visitor, &dependencies);
  llvm::sort(dependencies, [](const Dependency &a, const Dependency &b) {
    return a.Path < b.Path;
  });
  dependencies.erase(std::unique(dependencies.begin(), dependencies.end(),
                                 [](const Dependency &a, const Dependency &b) {
                                   return a.Path == b.Path;
                                 }),
                     dependencies.end());
  for (const Dependency &dependency : dependencies) {
    mix(dependency.Path);
    mix(llvm::utohexstr(dependency.Hash));
  }
  mix(pllvm::version());
  CXString clangVersion = clang_getClangVersion();
  mix(clang_getCString(clangVersion));
  clang_disposeString(clangVersion);
  for (const std::string &argument : argumentStorage)
    mix(argument);
  clang_disposeTranslationUnit(unit);
  clang_disposeIndex(index);
  if (removeUmbrella)
    llvm::sys::fs::remove(umbrellaPath);
  return hash;
}

CImporter::CImporter(semir::Module &module, CImportOptions options,
                     CImportHooks &hooks, DiagnosticEngine &diagnostics)
    : Implementation(std::make_unique<Impl>(module, std::move(options), hooks,
                                            diagnostics)) {}

CImporter::~CImporter() = default;

bool CImporter::isSkippedMacro(llvm::StringRef qualifiedName) const {
  return Implementation->SkippedMacros.contains(qualifiedName);
}

void CImporter::importHeader(llvm::StringRef header,
                             llvm::StringRef nameSpace) {
  std::string owned = header.str();
  Implementation->importCHeaders(owned, nameSpace);
}

void CImporter::importHeaders(llvm::ArrayRef<std::string> headers,
                              llvm::StringRef nameSpace) {
  Implementation->importCHeaders(headers, nameSpace);
}

bool CImporter::isCAbiAggregate(semir::TypeId type) const {
  return Implementation->isCAbiAggregate(type);
}

bool CImporter::classifyCAbiSignature(
    semir::TypeId returnType, llvm::ArrayRef<semir::TypeId> params,
    CAbiInfo &returnAbi, llvm::SmallVectorImpl<CAbiInfo> &parameterAbi) {
  return Implementation->classifyCAbiSignature(returnType, params, returnAbi,
                                               parameterAbi);
}

void CImporter::createCExportWrapper(semir::FunctionId sourceFunction,
                                     llvm::ArrayRef<CAbiInfo> parameterAbi,
                                     CAbiInfo returnAbi) {
  Implementation->createCExportWrapper(sourceFunction, parameterAbi, returnAbi);
}

semir::AttributeId CImporter::makeCAbiExtensionAttribute(semir::TypeId type) {
  return Implementation->makeCAbiExtensionAttribute(type);
}

void CImporter::addTargetExtensionAttributes(semir::Function &function) {
  Implementation->addTargetExtensionAttributes(function);
}

} // namespace pllvm::codegen
