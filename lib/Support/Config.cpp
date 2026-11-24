// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "pllvm/Support/Version.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm {

Config::Config() {
  LLVMVersion = LLVM_VERSION_MAJOR;
  LLVMVersionFull = llvmVersionFull();
}

void Config::setTarget(llvm::StringRef triple) {
  TargetTriple = triple.str();
  llvm::Triple parsed(triple);
  Arch = parsed.getArchName().str();
  OS = parsed.getOSName().str();
  Environment = parsed.getEnvironmentName().str();
  PointerWidth = parsed.getArchPointerBitWidth();
  if (PointerWidth == 0)
    PointerWidth = 32;
}

void Config::setTargetFeatures(llvm::StringRef features) {
  Features.clear();
  llvm::SmallVector<llvm::StringRef, 8> parts;
  features.split(parts, ',');
  for (llvm::StringRef part : parts) {
    part = part.trim();
    if (!part.empty())
      Features.push_back(part.str());
  }
}

void Config::define(llvm::StringRef name, llvm::StringRef value) {
  Values[name] = value.str();
}

bool Config::has(llvm::StringRef name) const { return Values.contains(name); }

std::optional<llvm::StringRef> Config::get(llvm::StringRef name) const {
  auto it = Values.find(name);
  if (it == Values.end())
    return std::nullopt;
  return llvm::StringRef(it->second);
}

bool Config::hasFeature(llvm::StringRef feature) const {
  for (const std::string &candidate : Features) {
    if (candidate == feature || candidate == ("+" + feature).str())
      return true;
  }
  return false;
}

bool Config::evaluate(llvm::StringRef expression) const {
  struct Parser {
    const Config &Self;
    llvm::StringRef Text;
    size_t Position = 0;

    void skip() {
      while (Position < Text.size() &&
             (Text[Position] == ' ' || Text[Position] == '\t' ||
              Text[Position] == '\n'))
        ++Position;
    }
    bool consume(llvm::StringRef text) {
      skip();
      if (Text.substr(Position).starts_with(text)) {
        Position += text.size();
        return true;
      }
      return false;
    }
    bool atEnd() {
      skip();
      return Position >= Text.size();
    }
    std::optional<std::string> parseString() {
      skip();
      if (Position >= Text.size())
        return std::nullopt;
      if (Text[Position] == '"') {
        ++Position;
        size_t start = Position;
        while (Position < Text.size() && Text[Position] != '"')
          ++Position;
        std::string value = Text.slice(start, Position).str();
        if (Position < Text.size())
          ++Position;
        return value;
      }
      size_t start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.' || Text[Position] == '-'))
        ++Position;
      if (start == Position)
        return std::nullopt;
      return Text.slice(start, Position).str();
    }
    std::optional<std::string> parseIdentifier() {
      skip();
      size_t start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.'))
        ++Position;
      if (start == Position)
        return std::nullopt;
      return Text.slice(start, Position).str();
    }
    std::optional<llvm::SmallVector<std::string, 2>> parseCallArgs() {
      llvm::SmallVector<std::string, 2> args;
      if (consume(")"))
        return args;
      while (true) {
        auto value = parseString();
        if (!value)
          return std::nullopt;
        args.push_back(*value);
        if (consume(")"))
          break;
        if (!consume(","))
          return std::nullopt;
      }
      return args;
    }
    bool evaluateOr() {
      bool value = evaluateAnd();
      while (consume("||"))
        value = evaluateAnd() || value;
      return value;
    }
    bool evaluateAnd() {
      bool value = evaluateUnary();
      while (consume("&&"))
        value = evaluateUnary() && value;
      return value;
    }
    bool evaluateUnary() {
      if (consume("!"))
        return !evaluateUnary();
      if (consume("(")) {
        bool value = evaluateOr();
        (void)consume(")");
        return value;
      }
      return evaluateComparison();
    }
    bool evaluateComparison() {
      auto left = parseValue();
      if (!left)
        return false;
      for (llvm::StringRef op : {"==", "!=", "<=", ">=", "<", ">", "="}) {
        if (!consume(op))
          continue;
        auto right = parseValue();
        if (!right)
          return false;
        if (*left == "target_feature" || *left == "feature") {
          bool enabled = Self.hasFeature(*right);
          return op == "==" || op == "=" ? enabled : !enabled;
        }
        if (op == "==" || op == "=")
          return *left == *right;
        if (op == "!=")
          return *left != *right;
        unsigned lhs = 0;
        unsigned rhs = 0;
        if (llvm::StringRef(*left).getAsInteger(10, lhs) ||
            llvm::StringRef(*right).getAsInteger(10, rhs))
          return false;
        if (op == "<")
          return lhs < rhs;
        if (op == "<=")
          return lhs <= rhs;
        if (op == ">")
          return lhs > rhs;
        return lhs >= rhs;
      }
      return *left == "true" || *left == "1";
    }
    std::optional<std::string> parseValue() {
      skip();
      if (Position >= Text.size())
        return std::nullopt;
      if (Text[Position] == '"')
        return parseString();
      if (Text[Position] == '@')
        ++Position;
      std::string name = parseIdentifier().value_or("");
      if (name.empty())
        return std::nullopt;
      if (llvm::StringRef(name).starts_with("pllvm."))
        name = name.substr(6);
      std::string lower = name;
      if (consume("(")) {
        auto args = parseCallArgs();
        if (!args)
          return std::nullopt;
        auto first = args->empty() ? std::string() : args->front();
        if (name == "cfg" || name == "has")
          return Self.has(first) ? "true" : "false";
        if (name == "cfg_value") {
          auto value = Self.get(first);
          return value ? value->str() : std::string();
        }
        if (name == "llvm_version")
          return std::to_string(Self.getLLVMVersion());
        if (name == "llvm_version_full")
          return Self.getLLVMVersionFull().str();
        if (name == "llvm_version_at_least") {
          unsigned version = 0;
          if (llvm::StringRef(first).getAsInteger(10, version) ||
              Self.getLLVMVersion() < version)
            return "false";
          return "true";
        }
        if (name == "target_triple")
          return Self.getTargetTriple().str();
        if (name == "target_arch")
          return Self.getArch().str();
        if (name == "target_os")
          return Self.getOS().str();
        if (name == "target_env")
          return Self.getEnvironment().str();
        if (name == "target_pointer_width")
          return std::to_string(Self.getPointerWidth());
        if (name == "target_cpu")
          return Self.getTargetCPU().str();
        if (name == "target_feature" || name == "feature")
          return Self.hasFeature(first) ? "true" : "false";
        if (name == "str_eq" && args->size() == 2)
          return (*args)[0] == (*args)[1] ? "true" : "false";
        return std::nullopt;
      }
      bool numeric = !name.empty() && llvm::all_of(name, [](char c) {
        return llvm::isDigit(c);
      });
      if (numeric)
        return name;
      if (name == "true")
        return "true";
      if (name == "false")
        return "false";
      if (name == "llvm_version")
        return std::to_string(Self.getLLVMVersion());
      if (name == "llvm_version_full")
        return Self.getLLVMVersionFull().str();
      if (name == "target_triple")
        return Self.getTargetTriple().str();
      if (name == "target_arch")
        return Self.getArch().str();
      if (name == "target_os")
        return Self.getOS().str();
      if (name == "target_env")
        return Self.getEnvironment().str();
      if (name == "target_pointer_width")
        return std::to_string(Self.getPointerWidth());
      if (name == "target_cpu")
        return Self.getTargetCPU().str();
      if (name == "target_feature" || name == "feature")
        return name;
      return Self.has(lower) ? "true" : "false";
    }
  };
  Parser parser{*this, expression};
  return parser.evaluateOr();
}

bool Config::evaluateAtom(llvm::StringRef expression) const {
  expression = expression.trim();
  if (expression.starts_with("cfg")) {
    expression = expression.drop_front(3).trim();
    if (expression.starts_with("(") && expression.ends_with(")"))
      expression = expression.drop_front().drop_back().trim();
  }

  for (llvm::StringRef op : {"==", "!=", "<=", ">=", "<", ">", "="}) {
    size_t position = expression.find(op);
    if (position == llvm::StringRef::npos)
      continue;
    llvm::StringRef lhs = expression.take_front(position).trim();
    llvm::StringRef rhs = expression.drop_front(position + op.size()).trim();
    if (rhs.size() >= 2 && rhs.front() == '"' && rhs.back() == '"')
      rhs = rhs.slice(1, rhs.size() - 1);
    if (lhs == "llvm_version" || lhs == "llvm-version") {
      unsigned version = 0;
      if (rhs.getAsInteger(10, version))
        return false;
      if (op == "==")
        return LLVMVersion == version;
      if (op == "!=")
        return LLVMVersion != version;
      if (op == "<")
        return LLVMVersion < version;
      if (op == "<=")
        return LLVMVersion <= version;
      if (op == ">")
        return LLVMVersion > version;
      return LLVMVersion >= version;
    }
    llvm::StringRef actual;
    if (lhs == "target_arch")
      actual = Arch;
    else if (lhs == "target_os")
      actual = OS;
    else if (lhs == "target_env")
      actual = Environment;
    else if (lhs == "target_pointer_width")
      actual = PointerWidth == 64 ? "64" : "32";
    else if (lhs == "target_feature" || lhs == "feature") {
      bool enabled = hasFeature(rhs);
      return op == "==" || op == "=" ? enabled : !enabled;
    } else {
      auto value = get(lhs);
      if (!value)
        return false;
      actual = *value;
    }
    if (op == "==" || op == "=")
      return actual == rhs;
    if (op == "!=")
      return actual != rhs;
    return false;
  }

  return has(expression);
}

} // namespace pllvm
