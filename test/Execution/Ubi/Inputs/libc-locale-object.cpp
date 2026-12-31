// SPDX-License-Identifier: Apache-2.0
#include <cerrno>
#include <clocale>
#include <cstdio>

int main() {
  locale_t C = newlocale(LC_CTYPE_MASK, "C", 0);
  printf("c=%d\n", C != 0);
  locale_t P = newlocale(LC_ALL_MASK, "POSIX", 0);
  printf("posix=%d\n", P != 0);
  locale_t M0 = newlocale(0, "C", 0);
  printf("mask0=%d\n", M0 != 0);
  locale_t E = newlocale(LC_CTYPE_MASK, "", 0);
  printf("empty=%d\n", E != 0);

  errno = 0;
  locale_t BadMask = newlocale(0x8000, "C", 0);
  printf("badmask=%d errno=%d\n", BadMask != 0, errno);
  errno = 0;
  locale_t Bogus = newlocale(LC_CTYPE_MASK, "bogus", 0);
  printf("bogus=%d errno=%d\n", Bogus != 0, errno);
  errno = 0;
  locale_t NullName = newlocale(LC_CTYPE_MASK, nullptr, 0);
  printf("nullname=%d errno=%d\n", NullName != 0, errno);

  locale_t Dup = duplocale(C);
  printf("dup=%d\n", Dup != 0);
  locale_t Base = newlocale(LC_NUMERIC_MASK, "C", C);
  printf("base=%d\n", Base != 0);

  printf("global=%d\n", uselocale(nullptr) == LC_GLOBAL_LOCALE);
  locale_t Prev = uselocale(C);
  printf("setprev=%d\n", Prev == LC_GLOBAL_LOCALE);
  printf("now=%d\n", uselocale(nullptr) == C);
  locale_t Old = uselocale(LC_GLOBAL_LOCALE);
  printf("restore=%d\n", Old == C);
  printf("global2=%d\n", uselocale(nullptr) == LC_GLOBAL_LOCALE);

  freelocale(C);
  freelocale(P);
  freelocale(M0);
  freelocale(E);
  freelocale(Dup);
  freelocale(Base);
  printf("freed=1\n");
  return 0;
}

extern "C" int staleUselocale() {
  locale_t C = newlocale(LC_CTYPE_MASK, "C", 0);
  freelocale(C);
  uselocale(C);
  return 0;
}

extern "C" int freeActive() {
  locale_t C = newlocale(LC_CTYPE_MASK, "C", 0);
  uselocale(C);
  freelocale(C);
  return 0;
}

extern "C" int freeNull() {
  freelocale(static_cast<locale_t>(0));
  return 0;
}

extern "C" int dupNull() {
  duplocale(static_cast<locale_t>(0));
  return 0;
}

extern "C" int newBadBase() {
  newlocale(LC_CTYPE_MASK, "C", LC_GLOBAL_LOCALE);
  return 0;
}
