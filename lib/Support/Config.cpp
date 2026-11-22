// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm {

Config::Config() = default;

void Config::setTarget(llvm::StringRef triple) {
  TargetTriple = triple.str();
  llvm::Triple parsed(triple);
  Arch = parsed.getArchName().str();
  OS = parsed.getOSName().str();
  Environment = parsed.getEnvironmentName().str();
  PointerWidth = parsed.isArch64Bit() ? 64 : 32;
}

void Config::setTargetFeatures(llvm::StringRef features) {
  Features.clear();
  llvm::SmallVector<llvm::StringRef, 8> parts;
  features.split(parts, ',');
  for (llvm::StringRef part : parts) {
    part = part.trim();
    if (!part.empty())
      Features.push_back(part);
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
  for (llvm::StringRef candidate : Features) {
    if (candidate == feature || candidate == ("+" + feature).str())
      return true;
  }
  return false;
}

bool Config::evaluate(llvm::StringRef expression) const {
  expression = expression.trim();
  while (expression.starts_with("(") && expression.ends_with(")"))
    expression = expression.drop_front().drop_back().trim();
  if (expression.empty())
    return false;
  if (expression.starts_with("!"))
    return !evaluate(expression.drop_front());
  if (expression.contains("||")) {
    // The language permits only a single predicate or its negation. Treat
    // alternatives conservatively as an error unless both sides are explicit.
    size_t split = expression.find("||");
    return evaluate(expression.take_front(split)) ||
           evaluate(expression.drop_front(split + 2));
  }
  if (expression.contains("&&")) {
    size_t split = expression.find("&&");
    return evaluate(expression.take_front(split)) &&
           evaluate(expression.drop_front(split + 2));
  }
  return evaluateAtom(expression);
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
    else if (lhs == "target_feature") {
      bool enabled = hasFeature(rhs);
      return op == "==" ? enabled : !enabled;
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
