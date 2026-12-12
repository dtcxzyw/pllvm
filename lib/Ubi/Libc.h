// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBC_H
#define PLLVM_LIB_UBI_LIBC_H

#include "pllvm/Ubi/Ubi.h"

#include "TargetABI.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/Support/Error.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <vector>

namespace pllvm::ubi {

/// Implements the system-library calls needed by the interpreter.
///
/// A call that is not handled here returns std::nullopt and stays available
/// to the built-in llvm::ubi::Library fallback.
class Libc {
public:
  Libc(HostEnvironment &Env, llvm::ubi::Context &Ctx);

  /// Seeds the libc globals that the guest module declares, such as stdout and
  /// stderr. Call this after Context::initGlobalValues().
  llvm::Error initializeGlobals();

  std::optional<llvm::ubi::AnyValue>
  call(llvm::Function &Callee, llvm::CallBase &CB,
       llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);

private:
  std::optional<llvm::ubi::AnyValue>
  callStat(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callDirent(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callMath(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callPoll(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callSocket(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callTermios(llvm::Function &Callee, llvm::CallBase &CB,
              llvm::ArrayRef<llvm::ubi::AnyValue> Args,
              llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callLocale(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callRegex(llvm::Function &Callee, llvm::CallBase &CB,
            llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callResource(llvm::Function &Callee, llvm::CallBase &CB,
               llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callMisc(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callUser(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callSyslog(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callEvent(llvm::Function &Callee, llvm::CallBase &CB,
            llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callUio(llvm::Function &Callee, llvm::CallBase &CB,
          llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callInet(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callStdioVa(llvm::Function &Callee, llvm::CallBase &CB,
              llvm::ArrayRef<llvm::ubi::AnyValue> Args,
              llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callUnistd(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callScanf(llvm::Function &Callee, llvm::CallBase &CB,
            llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callWide(llvm::Function &Callee, llvm::CallBase &CB,
           llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callErr(llvm::Function &Callee, llvm::CallBase &CB,
          llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callIpc(llvm::Function &Callee, llvm::CallBase &CB,
          llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  callMemory(llvm::Function &Callee, llvm::CallBase &CB,
             llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);

  static constexpr int ErrnoOverflow = 75;
  static constexpr int ErrnoNoMem = 12;
  static constexpr int ErrnoRange = 34;
  static constexpr int ErrnoInvalid = 22;
  static constexpr int ErrnoBadFd = 9;
  static constexpr uint16_t CtypeUpperBit = 0x0100;
  static constexpr uint16_t CtypeLowerBit = 0x0200;
  static constexpr uint16_t CtypeAlphaBit = 0x0400;
  static constexpr uint16_t CtypeDigitBit = 0x0800;
  static constexpr uint16_t CtypeXDigitBit = 0x1000;
  static constexpr uint16_t CtypeSpaceBit = 0x2000;
  static constexpr uint16_t CtypePrintBit = 0x4000;
  static constexpr uint16_t CtypeGraphBit = 0x8000;
  static constexpr uint16_t CtypeBlankBit = 0x0001;
  static constexpr uint16_t CtypeCntrlBit = 0x0002;
  static constexpr uint16_t CtypePunctBit = 0x0004;
  static constexpr uint16_t CtypeAlnumBit = 0x0008;

  std::optional<llvm::ubi::AnyValue>
  clockGetTime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec, bool Time64);

  std::optional<llvm::ubi::AnyValue>
  printf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fprintf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  puts(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fputc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fputs(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fwrite(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  putchar(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);

  std::optional<llvm::ubi::AnyValue>
  errnoLocation(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strerror(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  perror(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);

  std::optional<llvm::ubi::AnyValue>
  strlen(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strnlen(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcmp(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strncmp(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcpy(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strncpy(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcat(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strncat(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strchr(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strrchr(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strstr(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  memcmp(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  memchr(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strdup(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strspn(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcspn(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strpbrk(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strndup(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcoll(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtok(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtokR(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strcasecmp(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strncasecmp(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
              llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  memmem(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  memrchr(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strsep(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  realloc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);

  std::optional<llvm::ubi::AnyValue>
  clock(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  time(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  gettimeofday(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  nanosleep(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  sleep(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  usleep(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  clockGetRes(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
              llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  times(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  clockGetCpuClockId(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                     llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  localtime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  gmtime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  localtimeR(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  gmtimeR(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  mktime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  timegm(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strftime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  difftime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  clockNanosleep(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                 llvm::ubi::ExecutorBase &Exec);

  std::optional<llvm::ubi::AnyValue>
  strtol(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtoul(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtoll(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtoull(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtod(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  strtof(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  atoi(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  atol(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  rand(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  srand(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  random(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  srandom(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  abs(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  labs(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  llabs(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  alignedAlloc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  posixMemalign(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  reallocarray(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getopt(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getoptLong(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getoptLongOnly(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                 llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fcntl(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  sysconf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  uname(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  assertFail(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
             llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  snprintf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  sprintf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fopen(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fclose(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fflush(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fileno(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fread(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fgets(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fgetc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  feof(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ferror(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ungetc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fseek(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ftell(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  rewind(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  setvbuf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  freopen(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getline(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getdelim(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getenv(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  setenv(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  unsetenv(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  open(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  close(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  read(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  write(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  lseek(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  access(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  unlink(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  rename(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getcwd(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  chdir(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getpid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  isatty(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  dup(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ctypeBLoc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ctypeTolowerLoc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                  llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ctypeToupperLoc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                  llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ctypeGetMbCurMax(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                   llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  tolower(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  toupper(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ctypeTest(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec, uint16_t Mask);
  std::optional<llvm::ubi::AnyValue>
  isascii(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  toascii(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  mkdir(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  rmdir(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  chmod(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fchmod(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  umask(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getuid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  geteuid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getgid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getegid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  getppid(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  dup2(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  pipe(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fsync(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  ftruncate(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
            llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  truncate(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  readlink(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
           llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  symlink(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  link(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  remove(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);

  /// Formats Args[FormatArg..] into \p Output. Returns the number of bytes
  /// written, or std::nullopt after reporting malformed input.
  std::optional<int> formatMessage(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                                   unsigned FormatArg,
                                   llvm::ubi::ExecutorBase &Exec,
                                   std::string &Output);

  std::optional<llvm::ubi::AnyValue>
  strto(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec,
        bool Signed, bool LongLong);

  std::FILE *getFile(const llvm::ubi::AnyValue &Arg,
                     llvm::ubi::ExecutorBase &Exec);
  llvm::ubi::MemoryObject *getFileObject(const llvm::ubi::AnyValue &Arg,
                                         llvm::ubi::ExecutorBase &Exec);
  std::optional<int> getHostFd(int GuestFd, llvm::ubi::ExecutorBase &Exec);
  int registerFd(int HostFd);

  std::optional<uint8_t> loadByte(const llvm::ubi::AnyValue &Ptr,
                                  llvm::ubi::ExecutorBase &Exec);
  std::optional<std::vector<uint8_t>> loadBytes(const llvm::ubi::AnyValue &Ptr,
                                                uint64_t Size,
                                                llvm::ubi::ExecutorBase &Exec);
  bool storeBytes(const llvm::ubi::AnyValue &Ptr, llvm::ArrayRef<uint8_t> Bytes,
                  llvm::ubi::ExecutorBase &Exec);
  std::optional<std::vector<uint8_t>>
  readStringUpTo(const llvm::ubi::AnyValue &Ptr, uint64_t Max, bool &Terminated,
                 llvm::ubi::ExecutorBase &Exec);
  llvm::ubi::AnyValue addToPointer(const llvm::ubi::Pointer &Ptr,
                                   uint64_t Offset) const;
  llvm::ubi::AnyValue nullPointer() const;

  unsigned getSizeTBits() const;
  unsigned getSSizeTBits() const;
  unsigned getOffTBits() const;
  uint64_t getMaxAlign() const;
  int getErrno() const;
  void setErrno(int Value);
  llvm::Expected<llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
  allocateString(llvm::StringRef Name, llvm::StringRef Value);

  llvm::Expected<llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
  allocateStream(llvm::StringRef Name, std::FILE *File);
  llvm::Expected<llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
  allocateFile(llvm::StringRef Name, std::FILE *File);

  llvm::Error
  seedGlobal(llvm::StringRef Name,
             const llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> &Obj);
  llvm::Error seedGlobalValue(llvm::StringRef Name,
                              const llvm::ubi::AnyValue &Value, llvm::Type *Ty);
  llvm::Error seedIntegerGlobal(llvm::StringRef Name, int64_t Value);
  llvm::Error seedPointerGlobal(llvm::StringRef Name,
                                const llvm::ubi::AnyValue &Value);
  llvm::Error rebuildEnvironment();
  llvm::Error initializeCTypes();

  HostEnvironment &Env;
  llvm::ubi::Context &Ctx;
  std::optional<TargetABI> ABI;
  llvm::DenseMap<uint64_t, std::FILE *> Files;
  llvm::DenseMap<int, llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
      StrErrorCache;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StdinObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StdoutObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StderrObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> ErrnoObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> EnvironObj;
  std::vector<std::string> Environment;
  std::vector<llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
      EnvironmentObjects;
  llvm::DenseMap<int, int> Fds;
  int NextFd = 3;
  std::optional<llvm::ubi::Pointer> StrtokNext;
  std::optional<llvm::ubi::Pointer> GetoptNext;
  uint32_t RandState = 1;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> TmLocalObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> TmGmObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> DirentBuf;
  llvm::DenseMap<uint64_t, void *> Dirs;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeBTable;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeLowerTable;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeUpperTable;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeBLoc;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeLowerLoc;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> CtypeUpperLoc;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBC_H
