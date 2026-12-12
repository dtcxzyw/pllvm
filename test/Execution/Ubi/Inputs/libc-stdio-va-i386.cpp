// SPDX-License-Identifier: Apache-2.0
//
// Builds an i386 System V va_list by hand. On i386 a va_list is simply a
// pointer to the next stack argument, so the test fills a stack word array
// and passes a pointer to its first element.

// The parameter type is declared as void * so that host-side clang-tidy can
// type-check this file even though it models an i386 target va_list value.
extern "C" {
int vprintf(const char *, void *);
int vsnprintf(char *, unsigned int, const char *, void *);
int printf(const char *, ...);
}

static unsigned Stack[32];
static char Buffer[64];

static void putInt(unsigned Index, int Value) {
  __builtin_memcpy(&Stack[Index], &Value, sizeof(Value));
}

static void putPointer(unsigned Index, const void *Value) {
  __builtin_memcpy(&Stack[Index], &Value, sizeof(Value));
}

static void putLongLong(unsigned Index, long long Value) {
  __builtin_memcpy(&Stack[Index], &Value, sizeof(Value));
}

static void putDouble(unsigned Index, double Value) {
  __builtin_memcpy(&Stack[Index], &Value, sizeof(Value));
}

static void putLongDouble(unsigned Offset, long double Value) {
  __builtin_memcpy(reinterpret_cast<char *>(Stack) + Offset, &Value,
                   sizeof(Value));
}

int main() {
  putInt(0, 42);
  putPointer(1, "i386");
  putLongLong(2, 9876543210LL);
  putDouble(4, 1.5);
  int Result =
      vprintf("i386 %d %s %lld %.1f\n", reinterpret_cast<char *>(Stack));
  printf("i386-r=%d\n", Result);

  putInt(0, 7);
  putPointer(1, "buf");
  Result = vsnprintf(Buffer, sizeof(Buffer), "i386 vsnprintf %d %s",
                     static_cast<void *>(Stack));
  printf("i386 vsnprintf [%s] n=%d\n", Buffer, Result);

  static const char *TruncFormat = "abcdef";
  Result = vsnprintf(Buffer, 5, TruncFormat, static_cast<void *>(Stack));
  printf("i386 trunc r=%d buf=[%s]\n", Result, Buffer);

  putLongDouble(0, 1.25L);
  putLongDouble(12, 2.5L);
  Result = vprintf("%Lf %.1Le\n", reinterpret_cast<char *>(Stack));
  printf("i386 long-double-r=%d\n", Result);
  return 0;
}
