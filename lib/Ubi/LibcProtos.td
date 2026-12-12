// SPDX-License-Identifier: Apache-2.0
//
// Declarative prototypes for the host libc shims. pllvm-libc-tblgen turns these
// records into the C++ dispatch table in LibcProtos.inc.
//
// CType names describe C-level types. Their widths and alignments are resolved
// from the guest target triple, never from the host.

class CType;

def Void : CType;
def Int : CType;
def Long : CType;
def LongLong : CType;
def TimeT : CType;
def ClockIdT : CType;
def SizeT : CType;
def Ptr : CType;

class LibcFunc {
  string Name;
  CType Return;
  list<CType> Params = [];
  bit VarArg = 0;
}

// int clock_gettime(clockid_t clockid, struct timespec *tp);
def ClockGetTime : LibcFunc {
  let Name = "clock_gettime";
  let Return = Int;
  let Params = [ClockIdT, Ptr];
}

// int __clock_gettime64(clockid_t clockid, struct __timespec64 *tp);
def ClockGetTime64 : LibcFunc {
  let Name = "__clock_gettime64";
  let Return = Int;
  let Params = [ClockIdT, Ptr];
}

// int printf(const char *format, ...);
def Printf : LibcFunc {
  let Name = "printf";
  let Return = Int;
  let Params = [Ptr];
  let VarArg = 1;
}

// int fprintf(FILE *stream, const char *format, ...);
def Fprintf : LibcFunc {
  let Name = "fprintf";
  let Return = Int;
  let Params = [Ptr, Ptr];
  let VarArg = 1;
}

// int puts(const char *s);
def Puts : LibcFunc {
  let Name = "puts";
  let Return = Int;
  let Params = [Ptr];
}

// int fputc(int c, FILE *stream);
def Fputc : LibcFunc {
  let Name = "fputc";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int fputs(const char *s, FILE *stream);
def Fputs : LibcFunc {
  let Name = "fputs";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
def Fwrite : LibcFunc {
  let Name = "fwrite";
  let Return = SizeT;
  let Params = [Ptr, SizeT, SizeT, Ptr];
}

// int putchar(int c);
def Putchar : LibcFunc {
  let Name = "putchar";
  let Return = Int;
  let Params = [Int];
}
