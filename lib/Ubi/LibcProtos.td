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
