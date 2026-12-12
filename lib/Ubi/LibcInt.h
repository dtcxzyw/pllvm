// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBCINT_H
#define PLLVM_LIB_UBI_LIBCINT_H

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"

#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

using namespace llvm;

namespace pllvm::ubi {

struct ParsedInteger {
  uint64_t Value = 0;
  const char *End = nullptr;
  bool Overflow = false;
};

/// Parses \p Text as a C integer. The C23 form additionally recognizes the
/// `0b` binary prefix for base 0 and base 2, matching glibc's `__isoc23_*`
/// aliases.
inline ParsedInteger parseInteger(StringRef Text, int Base, bool Signed,
                                  bool C23) {
  const char *Begin = Text.data();
  const char *PrefixPos = nullptr;
  if (Base == 0 || Base == 2) {
    const char *P = Begin;
    while (std::isspace(static_cast<unsigned char>(*P)))
      ++P;
    if (*P == '+' || *P == '-')
      ++P;
    size_t Offset = static_cast<size_t>(P - Begin);
    if (Offset + 2 < Text.size() && P[0] == '0' &&
        (P[1] == 'b' || P[1] == 'B') && (P[2] == '0' || P[2] == '1'))
      PrefixPos = P;
  }

  ParsedInteger Result;
  errno = 0;
  if (PrefixPos && !C23) {
    // Before C23, the "0b" prefix is not recognized: the parse stops after
    // the leading zero and leaves the 'b' unconsumed.
    Result.End = PrefixPos + 1;
    return Result;
  }

  const char *ParseBegin = Begin;
  SmallString<64> Adjusted;
  bool BinaryPrefix = PrefixPos != nullptr;
  if (BinaryPrefix) {
    // Preserve leading whitespace and the sign, drop only the "0b" prefix.
    Adjusted.append(Begin, PrefixPos);
    Adjusted.append(PrefixPos + 2, Text.end());
    ParseBegin = Adjusted.c_str();
  }

  char *End = nullptr;
  int ParseBase = BinaryPrefix ? 2 : Base;
  if (Signed)
    Result.Value =
        static_cast<uint64_t>(std::strtoll(ParseBegin, &End, ParseBase));
  else
    Result.Value =
        static_cast<uint64_t>(std::strtoull(ParseBegin, &End, ParseBase));
  Result.Overflow = errno == ERANGE;
  if (BinaryPrefix)
    Result.End = Begin + 2 + (End - ParseBegin);
  else
    Result.End = End;
  return Result;
}

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBCINT_H
