// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Demangle.h"

#include "llvm/ADT/StringExtras.h"

namespace pllvm {

namespace {
bool readLength(llvm::StringRef &text, size_t &length) {
  size_t digits = 0;
  while (digits < text.size() && llvm::isDigit(text[digits]))
    ++digits;
  if (digits == 0)
    return false;
  if (text.take_front(digits).getAsInteger(10, length))
    return false;
  text = text.drop_front(digits);
  return length <= text.size();
}
} // namespace

std::string demangle(llvm::StringRef symbol) {
  if (!symbol.starts_with("_pllvm_v1_"))
    return symbol.str();
  llvm::StringRef text = symbol.drop_front(10);
  size_t moduleLength = 0;
  if (!readLength(text, moduleLength))
    return symbol.str();
  llvm::StringRef module = text.take_front(moduleLength);
  text = text.drop_front(moduleLength);
  if (text.starts_with("_"))
    text = text.drop_front();
  size_t nameLength = 0;
  if (!readLength(text, nameLength))
    return symbol.str();
  llvm::StringRef name = text.take_front(nameLength);
  text = text.drop_front(nameLength);
  if (text.starts_with("_"))
    text = text.drop_front();
  std::string result = module.str();
  result += "::";
  result += name.str();
  if (!text.empty()) {
    result += "<";
    bool first = true;
    while (!text.empty()) {
      if (text.starts_with("T_")) {
        text = text.drop_front(2);
        size_t end = text.find('_');
        if (end == llvm::StringRef::npos)
          break;
        llvm::StringRef type = text.take_front(end);
        text = text.drop_front(end + 1);
        if (!first)
          result += ", ";
        result += type.str();
        first = false;
      } else if (text.starts_with("C_")) {
        text = text.drop_front(2);
        size_t digits = 0;
        while (digits < text.size() && llvm::isDigit(text[digits]))
          ++digits;
        if (!first)
          result += ", ";
        result += text.take_front(digits).str();
        text = text.drop_front(digits);
        if (text.starts_with("_"))
          text = text.drop_front();
        first = false;
      } else {
        break;
      }
    }
    result += ">";
  }
  return result;
}

} // namespace pllvm
