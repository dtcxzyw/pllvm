// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Demangle.h"

#include "pllvm/Support/Mangling.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>

namespace pllvm {

namespace {

class Reader {
public:
  explicit Reader(llvm::StringRef Text) : Text(Text) {}

  bool empty() const { return Position >= Text.size(); }
  char peek(size_t Offset = 0) const {
    return Position + Offset >= Text.size() ? '\0' : Text[Position + Offset];
  }
  bool consume(char C) {
    if (peek() != C)
      return false;
    ++Position;
    return true;
  }
  bool readNumber(size_t &Value) {
    size_t Start = Position;
    while (!empty() && llvm::isDigit(peek()))
      ++Position;
    if (Start == Position)
      return false;
    return !Text.slice(Start, Position).getAsInteger(10, Value);
  }
  bool readLength(llvm::StringRef &Value) {
    size_t Length = 0;
    if (!readNumber(Length) || Length > Text.size() - Position)
      return false;
    Value = Text.substr(Position, Length);
    Position += Length;
    return true;
  }
  bool readSeparatedLength(llvm::StringRef &Value) {
    size_t Length = 0;
    if (!readNumber(Length) || !consume('_') || Length > Text.size() - Position)
      return false;
    Value = Text.substr(Position, Length);
    Position += Length;
    return true;
  }
  bool readUntil(char Terminator, llvm::StringRef &Value) {
    size_t Start = Position;
    while (!empty() && peek() != Terminator)
      ++Position;
    if (empty())
      return false;
    Value = Text.slice(Start, Position);
    ++Position;
    return true;
  }
  bool readHexBytes(size_t ByteCount, std::string &Value) {
    if (ByteCount > (Text.size() - Position) / 2)
      return false;
    Value.clear();
    Value.reserve(ByteCount);
    for (size_t I = 0; I != ByteCount; ++I) {
      int High = llvm::hexDigitValue(peek());
      int Low = llvm::hexDigitValue(peek(1));
      if (High < 0 || Low < 0)
        return false;
      Value.push_back(static_cast<char>((High << 4) | Low));
      Position += 2;
    }
    return true;
  }

private:
  llvm::StringRef Text;
  size_t Position = 0;
};

} // namespace

static std::optional<std::string> parseType(Reader &Reader, unsigned Depth);

static std::optional<std::string> parseTypeName(Reader &Reader,
                                                unsigned Depth) {
  if (Depth > 64 || Reader.empty())
    return std::nullopt;
  char Kind = Reader.peek();
  switch (Kind) {
  case 'v':
    Reader.consume('v');
    return "void";
  case 'h':
    Reader.consume('h');
    return "half";
  case 'b':
    Reader.consume('b');
    return "bfloat";
  case 'f':
    Reader.consume('f');
    return "float";
  case 'd':
    Reader.consume('d');
    return "double";
  case 'x':
    Reader.consume('x');
    return "x86_fp80";
  case 'q':
    Reader.consume('q');
    return "fp128";
  case 'r':
    Reader.consume('r');
    return "ppc_fp128";
  case 'l':
    Reader.consume('l');
    return "label";
  case 'k':
    Reader.consume('k');
    return "token";
  case 'm':
    Reader.consume('m');
    return "metadata";
  case 'i': {
    Reader.consume('i');
    size_t Bits = 0;
    if (!Reader.readNumber(Bits))
      return std::nullopt;
    return "i" + std::to_string(Bits);
  }
  case 'y': {
    Reader.consume('y');
    size_t Bits = 0;
    if (!Reader.readNumber(Bits))
      return std::nullopt;
    return "b" + std::to_string(Bits);
  }
  case 'z':
    Reader.consume('z');
    return "x86_amx";
  case 'p': {
    Reader.consume('p');
    size_t AddressSpace = 0;
    if (!Reader.readNumber(AddressSpace))
      return std::nullopt;
    std::string Result = "ptr";
    if (AddressSpace != 0)
      Result += " addrspace(" + std::to_string(AddressSpace) + ")";
    return Result;
  }
  case 'a': {
    Reader.consume('a');
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    auto Element = parseType(Reader, Depth + 1);
    if (!Element)
      return std::nullopt;
    return "[" + std::to_string(Count) + " x " + *Element + "]";
  }
  case 'w':
  case 'W': {
    bool Scalable = Kind == 'W';
    Reader.consume(Kind);
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    auto Element = parseType(Reader, Depth + 1);
    if (!Element)
      return std::nullopt;
    std::string Result = "<";
    if (Scalable)
      Result += "vscale x ";
    Result += std::to_string(Count) + " x " + *Element + ">";
    return Result;
  }
  case 's': {
    Reader.consume('s');
    llvm::StringRef DefiningModule;
    llvm::StringRef Name;
    if (!Reader.readSeparatedLength(DefiningModule) || !Reader.consume('_') ||
        !Reader.readSeparatedLength(Name))
      return std::nullopt;
    std::string Result;
    if (!DefiningModule.empty())
      Result = DefiningModule.str() + "::";
    Result += Name.str();
    if (Reader.peek() != '_' ||
        (Reader.peek(1) != 'S' && Reader.peek(1) != 'P'))
      return Result;
    Reader.consume('_');
    bool Packed = Reader.peek() == 'P';
    Reader.consume(Reader.peek());
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    if (Packed)
      Result += " packed";
    Result += " {";
    for (size_t I = 0; I != Count; ++I) {
      auto Field = parseType(Reader, Depth + 1);
      if (!Field || !Reader.consume('_'))
        return std::nullopt;
      if (I)
        Result += ", ";
      Result += *Field;
    }
    Result += "}";
    return Result;
  }
  case 't': {
    Reader.consume('t');
    if (Reader.peek() != 'S' && Reader.peek() != 'P')
      return std::nullopt;
    bool Packed = Reader.peek() == 'P';
    Reader.consume(Reader.peek());
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    std::string Result = "{";
    for (size_t I = 0; I != Count; ++I) {
      auto Field = parseType(Reader, Depth + 1);
      if (!Field || !Reader.consume('_'))
        return std::nullopt;
      if (I)
        Result += ", ";
      Result += *Field;
    }
    Result += "}";
    if (Packed)
      Result += " packed";
    return Result;
  }
  case 'F': {
    Reader.consume('F');
    auto Result = parseType(Reader, Depth + 1);
    if (!Result || !Reader.consume('_'))
      return std::nullopt;
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    std::string Parameters;
    for (size_t I = 0; I != Count; ++I) {
      auto Parameter = parseType(Reader, Depth + 1);
      if (!Parameter || !Reader.consume('_'))
        return std::nullopt;
      if (I)
        Parameters += ", ";
      Parameters += *Parameter;
    }
    if (!Reader.empty() && (Reader.peek() == '0' || Reader.peek() == '1')) {
      bool VarArg = Reader.peek() == '1';
      Reader.consume(Reader.peek());
      if (VarArg) {
        if (!Parameters.empty())
          Parameters += ", ";
        Parameters += "...";
      }
    }
    return *Result + " (" + Parameters + ")";
  }
  case 'e': {
    Reader.consume('e');
    llvm::StringRef Name;
    if (!Reader.readSeparatedLength(Name))
      return std::nullopt;
    if (!Reader.consume('_'))
      return Name.str();
    size_t Count = 0;
    if (!Reader.readNumber(Count) || !Reader.consume('_'))
      return std::nullopt;
    std::string Result = Name.str();
    if (Count) {
      Result += "<";
      for (size_t I = 0; I != Count; ++I) {
        auto Parameter = parseType(Reader, Depth + 1);
        if (!Parameter || !Reader.consume('_'))
          return std::nullopt;
        if (I)
          Result += ", ";
        Result += *Parameter;
      }
      Result += ">";
    }
    size_t IntegerCount = 0;
    if (!Reader.readNumber(IntegerCount) || !Reader.consume('_'))
      return std::nullopt;
    if (IntegerCount) {
      Result += "[";
      for (size_t I = 0; I != IntegerCount; ++I) {
        size_t Value = 0;
        if (!Reader.readNumber(Value))
          return std::nullopt;
        if (I)
          Result += ", ";
        Result += std::to_string(Value);
        Reader.consume('_');
      }
      Result += "]";
    }
    return Result;
  }
  default:
    return std::nullopt;
  }
}

static std::optional<std::string> parseType(Reader &Reader, unsigned Depth) {
  return parseTypeName(Reader, Depth);
}

static std::optional<std::string> parseArgument(Reader &Reader) {
  if (Reader.empty())
    return std::nullopt;
  char Kind = Reader.peek();
  if (Kind == 'T') {
    Reader.consume('T');
    if (!Reader.consume('_'))
      return std::nullopt;
    auto Type = parseType(Reader, 0);
    if (!Type || !Reader.consume('_'))
      return std::nullopt;
    return Type;
  }
  if (Kind == 'C') {
    Reader.consume('C');
    size_t Bits = 0;
    if (!Reader.readNumber(Bits) || !Reader.consume('_'))
      return std::nullopt;
    llvm::StringRef Value;
    if (!Reader.readUntil('_', Value))
      return std::nullopt;
    (void)Bits;
    if (Value.starts_with("n"))
      return "-" + Value.drop_front().str();
    return Value.str();
  }
  if (Kind == 'F') {
    Reader.consume('F');
    size_t Bits = 0;
    if (!Reader.readNumber(Bits) || !Reader.consume('_'))
      return std::nullopt;
    llvm::StringRef Value;
    if (!Reader.readUntil('_', Value))
      return std::nullopt;
    (void)Bits;
    return "0x" + Value.str();
  }
  if (Kind == 'S') {
    Reader.consume('S');
    size_t Length = 0;
    std::string Value;
    if (!Reader.readNumber(Length) || !Reader.consume('_') ||
        !Reader.readHexBytes(Length, Value) || !Reader.consume('_'))
      return std::nullopt;
    std::string Escaped;
    llvm::raw_string_ostream Os(Escaped);
    llvm::printEscapedString(Value, Os);
    Os.flush();
    return "\"" + Escaped + "\"";
  }
  return std::nullopt;
}

std::string demangle(llvm::StringRef Symbol) {
  if (!Symbol.starts_with(ManglingPrefix))
    return Symbol.str();
  Reader Reader(Symbol.drop_front(ManglingPrefix.size()));
  llvm::StringRef Module;
  llvm::StringRef Name;
  if (!Reader.readLength(Module) || !Reader.consume('_') ||
      !Reader.readLength(Name) || !Reader.consume('_'))
    return Symbol.str();
  std::string Result = Module.str();
  Result += "::";
  Result += Name.str();
  if (Reader.empty())
    return Result;
  std::string Arguments;
  while (!Reader.empty()) {
    auto Argument = parseArgument(Reader);
    if (!Argument)
      return Symbol.str();
    if (!Arguments.empty())
      Arguments += ", ";
    Arguments += *Argument;
  }
  if (!Arguments.empty())
    Result += "<" + Arguments + ">";
  return Result;
}

} // namespace pllvm
