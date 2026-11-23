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
  explicit Reader(llvm::StringRef text) : Text(text) {}

  bool empty() const { return Position >= Text.size(); }
  char peek(size_t offset = 0) const {
    return Position + offset >= Text.size() ? '\0' : Text[Position + offset];
  }
  bool consume(char c) {
    if (peek() != c)
      return false;
    ++Position;
    return true;
  }
  bool readNumber(size_t &value) {
    size_t start = Position;
    while (!empty() && llvm::isDigit(peek()))
      ++Position;
    if (start == Position)
      return false;
    return !Text.slice(start, Position).getAsInteger(10, value);
  }
  bool readLength(llvm::StringRef &value) {
    size_t length = 0;
    if (!readNumber(length) || length > Text.size() - Position)
      return false;
    value = Text.substr(Position, length);
    Position += length;
    return true;
  }
  bool readSeparatedLength(llvm::StringRef &value) {
    size_t length = 0;
    if (!readNumber(length) || !consume('_') || length > Text.size() - Position)
      return false;
    value = Text.substr(Position, length);
    Position += length;
    return true;
  }
  bool readUntil(char terminator, llvm::StringRef &value) {
    size_t start = Position;
    while (!empty() && peek() != terminator)
      ++Position;
    if (empty())
      return false;
    value = Text.slice(start, Position);
    ++Position;
    return true;
  }
  bool readHexBytes(size_t byteCount, std::string &value) {
    if (byteCount > (Text.size() - Position) / 2)
      return false;
    value.clear();
    value.reserve(byteCount);
    for (size_t i = 0; i != byteCount; ++i) {
      int high = llvm::hexDigitValue(peek());
      int low = llvm::hexDigitValue(peek(1));
      if (high < 0 || low < 0)
        return false;
      value.push_back(static_cast<char>((high << 4) | low));
      Position += 2;
    }
    return true;
  }

private:
  llvm::StringRef Text;
  size_t Position = 0;
};

std::optional<std::string> parseType(Reader &reader, unsigned depth);

std::optional<std::string> parseTypeName(Reader &reader, unsigned depth) {
  if (depth > 64 || reader.empty())
    return std::nullopt;
  char kind = reader.peek();
  switch (kind) {
  case 'v':
    reader.consume('v');
    return "void";
  case 'h':
    reader.consume('h');
    return "half";
  case 'b':
    reader.consume('b');
    return "bfloat";
  case 'f':
    reader.consume('f');
    return "float";
  case 'd':
    reader.consume('d');
    return "double";
  case 'x':
    reader.consume('x');
    return "x86_fp80";
  case 'q':
    reader.consume('q');
    return "fp128";
  case 'r':
    reader.consume('r');
    return "ppc_fp128";
  case 'l':
    reader.consume('l');
    return "label";
  case 'k':
    reader.consume('k');
    return "token";
  case 'm':
    reader.consume('m');
    return "metadata";
  case 'i': {
    reader.consume('i');
    size_t bits = 0;
    if (!reader.readNumber(bits))
      return std::nullopt;
    return "i" + std::to_string(bits);
  }
  case 'y': {
    reader.consume('y');
    size_t bits = 0;
    if (!reader.readNumber(bits))
      return std::nullopt;
    return "b" + std::to_string(bits);
  }
  case 'z':
    reader.consume('z');
    return "x86_amx";
  case 'p': {
    reader.consume('p');
    size_t addressSpace = 0;
    if (!reader.readNumber(addressSpace) || !reader.consume('_'))
      return std::nullopt;
    auto pointee = parseType(reader, depth + 1);
    if (!pointee)
      return std::nullopt;
    std::string result = *pointee;
    if (result == "void")
      result = "ptr";
    else
      result += "*";
    if (addressSpace != 0)
      result += " addrspace(" + std::to_string(addressSpace) + ")";
    return result;
  }
  case 'a': {
    reader.consume('a');
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    auto element = parseType(reader, depth + 1);
    if (!element)
      return std::nullopt;
    return "[" + std::to_string(count) + " x " + *element + "]";
  }
  case 'w':
  case 'W': {
    bool scalable = kind == 'W';
    reader.consume(kind);
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    auto element = parseType(reader, depth + 1);
    if (!element)
      return std::nullopt;
    std::string result = "<";
    if (scalable)
      result += "vscale x ";
    result += std::to_string(count) + " x " + *element + ">";
    return result;
  }
  case 's': {
    reader.consume('s');
    llvm::StringRef definingModule;
    llvm::StringRef name;
    if (!reader.readSeparatedLength(definingModule) || !reader.consume('_') ||
        !reader.readSeparatedLength(name))
      return std::nullopt;
    std::string result;
    if (!definingModule.empty())
      result = definingModule.str() + "::";
    result += name.str();
    if (reader.peek() != '_' ||
        (reader.peek(1) != 'S' && reader.peek(1) != 'P'))
      return result;
    reader.consume('_');
    bool packed = reader.peek() == 'P';
    reader.consume(reader.peek());
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    if (packed)
      result += " packed";
    result += " {";
    for (size_t i = 0; i != count; ++i) {
      auto field = parseType(reader, depth + 1);
      if (!field || !reader.consume('_'))
        return std::nullopt;
      if (i)
        result += ", ";
      result += *field;
    }
    result += "}";
    return result;
  }
  case 't': {
    reader.consume('t');
    if (reader.peek() != 'S' && reader.peek() != 'P')
      return std::nullopt;
    bool packed = reader.peek() == 'P';
    reader.consume(reader.peek());
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    std::string result = "{";
    for (size_t i = 0; i != count; ++i) {
      auto field = parseType(reader, depth + 1);
      if (!field || !reader.consume('_'))
        return std::nullopt;
      if (i)
        result += ", ";
      result += *field;
    }
    result += "}";
    if (packed)
      result += " packed";
    return result;
  }
  case 'F': {
    reader.consume('F');
    auto result = parseType(reader, depth + 1);
    if (!result || !reader.consume('_'))
      return std::nullopt;
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    std::string parameters;
    for (size_t i = 0; i != count; ++i) {
      auto parameter = parseType(reader, depth + 1);
      if (!parameter || !reader.consume('_'))
        return std::nullopt;
      if (i)
        parameters += ", ";
      parameters += *parameter;
    }
    if (!reader.empty() && (reader.peek() == '0' || reader.peek() == '1')) {
      bool varArg = reader.peek() == '1';
      reader.consume(reader.peek());
      if (varArg) {
        if (!parameters.empty())
          parameters += ", ";
        parameters += "...";
      }
    }
    return *result + " (" + parameters + ")";
  }
  case 'e': {
    reader.consume('e');
    llvm::StringRef name;
    if (!reader.readSeparatedLength(name))
      return std::nullopt;
    if (!reader.consume('_'))
      return name.str();
    size_t count = 0;
    if (!reader.readNumber(count) || !reader.consume('_'))
      return std::nullopt;
    std::string result = name.str();
    if (count) {
      result += "<";
      for (size_t i = 0; i != count; ++i) {
        auto parameter = parseType(reader, depth + 1);
        if (!parameter || !reader.consume('_'))
          return std::nullopt;
        if (i)
          result += ", ";
        result += *parameter;
      }
      result += ">";
    }
    size_t integerCount = 0;
    if (!reader.readNumber(integerCount) || !reader.consume('_'))
      return std::nullopt;
    if (integerCount) {
      result += "[";
      for (size_t i = 0; i != integerCount; ++i) {
        size_t value = 0;
        if (!reader.readNumber(value))
          return std::nullopt;
        if (i)
          result += ", ";
        result += std::to_string(value);
        reader.consume('_');
      }
      result += "]";
    }
    return result;
  }
  default:
    return std::nullopt;
  }
}

std::optional<std::string> parseType(Reader &reader, unsigned depth) {
  return parseTypeName(reader, depth);
}

std::optional<std::string> parseArgument(Reader &reader) {
  if (reader.empty())
    return std::nullopt;
  char kind = reader.peek();
  if (kind == 'T') {
    reader.consume('T');
    if (!reader.consume('_'))
      return std::nullopt;
    auto type = parseType(reader, 0);
    if (!type || !reader.consume('_'))
      return std::nullopt;
    return type;
  }
  if (kind == 'C') {
    reader.consume('C');
    size_t bits = 0;
    if (!reader.readNumber(bits) || !reader.consume('_'))
      return std::nullopt;
    llvm::StringRef value;
    if (!reader.readUntil('_', value))
      return std::nullopt;
    (void)bits;
    if (value.starts_with("n"))
      return "-" + value.drop_front().str();
    return value.str();
  }
  if (kind == 'F') {
    reader.consume('F');
    size_t bits = 0;
    if (!reader.readNumber(bits) || !reader.consume('_'))
      return std::nullopt;
    llvm::StringRef value;
    if (!reader.readUntil('_', value))
      return std::nullopt;
    (void)bits;
    return "0x" + value.str();
  }
  if (kind == 'S') {
    reader.consume('S');
    size_t length = 0;
    std::string value;
    if (!reader.readNumber(length) || !reader.consume('_') ||
        !reader.readHexBytes(length, value) || !reader.consume('_'))
      return std::nullopt;
    std::string escaped;
    llvm::raw_string_ostream os(escaped);
    llvm::printEscapedString(value, os);
    os.flush();
    return "\"" + escaped + "\"";
  }
  return std::nullopt;
}

} // namespace

std::string demangle(llvm::StringRef symbol) {
  if (!symbol.starts_with(ManglingPrefix))
    return symbol.str();
  Reader reader(symbol.drop_front(ManglingPrefix.size()));
  llvm::StringRef module;
  llvm::StringRef name;
  if (!reader.readLength(module) || !reader.consume('_') ||
      !reader.readLength(name) || !reader.consume('_'))
    return symbol.str();
  std::string result = module.str();
  result += "::";
  result += name.str();
  if (reader.empty())
    return result;
  std::string arguments;
  while (!reader.empty()) {
    auto argument = parseArgument(reader);
    if (!argument)
      return symbol.str();
    if (!arguments.empty())
      arguments += ", ";
    arguments += *argument;
  }
  if (!arguments.empty())
    result += "<" + arguments + ">";
  return result;
}

} // namespace pllvm
