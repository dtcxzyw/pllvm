// SPDX-License-Identifier: Apache-2.0
//
// Builds an x86_64 System V va_list layout by hand and passes it to the
// va_list stdio shims. The interpreter does not model llvm.va_start yet, so
// the test fills the register save area and the overflow argument area
// directly. The shims only care about the pointer argument, so the test uses
// void * rather than naming the compiler's target-specific va_list type.

extern "C" {
struct _IO_FILE;
typedef struct _IO_FILE FILE;
extern FILE *Stdout asm("stdout");
int vprintf(const char *, void *);
int vfprintf(FILE *, const char *, void *);
int vsnprintf(char *, unsigned long, const char *, void *);
int vsprintf(char *, const char *, void *);
int printf(const char *, ...);
}

namespace {
struct VaTag {
  unsigned GpOffset;
  unsigned FpOffset;
  void *OverflowArgArea;
  void *RegSaveArea;
};
} // namespace

static VaTag Ap;
alignas(16) static unsigned char RegSave[176];
alignas(16) static unsigned char Overflow[128];
static char VsBuffer[64];
static char VSprintfBuffer[64];

static void putInt(unsigned Offset, int Value) {
  __builtin_memcpy(RegSave + Offset, &Value, sizeof(Value));
}

static void putLong(unsigned Offset, long Value) {
  __builtin_memcpy(RegSave + Offset, &Value, sizeof(Value));
}

static void putLongLong(unsigned Offset, long long Value) {
  __builtin_memcpy(RegSave + Offset, &Value, sizeof(Value));
}

static void putPointer(unsigned Offset, const void *Value) {
  __builtin_memcpy(RegSave + Offset, &Value, sizeof(Value));
}

static void putDouble(unsigned Offset, double Value) {
  __builtin_memcpy(RegSave + Offset, &Value, sizeof(Value));
}

static void putOverflowInt(unsigned Offset, int Value) {
  __builtin_memcpy(Overflow + Offset, &Value, sizeof(Value));
}

static void putOverflowPointer(unsigned Offset, const void *Value) {
  __builtin_memcpy(Overflow + Offset, &Value, sizeof(Value));
}

static void putOverflowLongDouble(unsigned Offset, long double Value) {
  __builtin_memcpy(Overflow + Offset, &Value, sizeof(Value));
}

static void resetList(unsigned GpOffset, unsigned FpOffset) {
  Ap = {GpOffset, FpOffset, Overflow, RegSave};
}

static void testVprintf() {
  putInt(0, 42);
  putPointer(8, "hello");
  putDouble(48, 2.5);
  putLong(16, -7L);
  putLongLong(24, 1234567890123LL);
  resetList(0, 48);
  int Result = vprintf("vprintf %d %s %.1f %ld %lld\n", &Ap);
  printf("vprintf-r=%d\n", Result);
}

static void testVfprintf() {
  putInt(0, 0x2a);
  putPointer(8, "vf");
  resetList(0, 48);
  int Result = vfprintf(Stdout, "vfprintf %x %s\n", &Ap);
  printf("vfprintf-r=%d\n", Result);
}

static void testVsnprintfOverflow() {
  for (int I = 0; I < 6; ++I)
    putInt(8 * I, I + 1);
  putOverflowInt(0, 7);
  putOverflowPointer(8, "tail");
  putDouble(48, 3.5);
  resetList(0, 48);
  int Result = vsnprintf(VsBuffer, sizeof(VsBuffer),
                         "vsnprintf %d %d %d %d %d %d %d %s %.1f", &Ap);
  printf("vsnprintf [%s] r=%d\n", VsBuffer, Result);
}

static void testVsnprintfTruncation() {
  static const char *TruncFormat = "abcdef";
  resetList(0, 48);
  int Result = vsnprintf(VsBuffer, 5, TruncFormat, &Ap);
  printf("trunc r=%d buf=[%s]\n", Result, VsBuffer);
}

static void testVsprintf() {
  putInt(0, 99);
  putPointer(8, "world");
  resetList(0, 48);
  int Result = vsprintf(VSprintfBuffer, "vsprintf %d %s", &Ap);
  printf("vsprintf [%s] r=%d\n", VSprintfBuffer, Result);
}

static void testVprintfLongDouble() {
  putOverflowLongDouble(0, 1.25L);
  putOverflowLongDouble(16, 2.5L);
  resetList(0, 48);
  int Result = vprintf("%Lf %.1Le\n", &Ap);
  printf("long-double-r=%d\n", Result);
}

int main() {
  testVprintf();
  testVfprintf();
  testVsnprintfOverflow();
  testVsnprintfTruncation();
  testVsprintf();
  testVprintfLongDouble();
  return 0;
}
