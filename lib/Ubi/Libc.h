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
#include <string>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Returns the glibc function name for a C23 alias such as
/// `__isoc23_strtol`. Other names are returned unchanged.
inline StringRef canonicalLibcName(StringRef Name) {
  constexpr StringLiteral Prefix = "__isoc23_";
  if (Name.starts_with(Prefix))
    return Name.drop_front(Prefix.size());
  // glibc's stdio headers route getline through these internal entry points.
  if (Name == "__getdelim")
    return "getdelim";
  if (Name == "__getline")
    return "getline";
  return Name;
}

/// Implements the system-library calls needed by the interpreter.
///
/// A call that is not handled here returns std::nullopt and stays available
/// to the interpreter's built-in Library fallback.
class Libc {
public:
  Libc(HostEnvironment &Env, Context &Ctx, StringRef ProgramName = StringRef());

  /// Seeds the libc globals that the guest module declares, such as stdout and
  /// stderr. Call this after Context::initGlobalValues().
  Error initializeGlobals();

  std::optional<AnyValue> call(Function &Callee, CallBase &CB,
                               ArrayRef<AnyValue> Args, ExecutorBase &Exec);

private:
  std::optional<AnyValue> callStat(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callDirent(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callGlob(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callMath(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callPoll(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callSocket(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callTermios(Function &Callee, CallBase &CB,
                                      ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec);
  std::optional<AnyValue> callLocale(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callRegex(Function &Callee, CallBase &CB,
                                    ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> callResource(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec);
  std::optional<AnyValue> callMisc(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callUser(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callSyslog(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> getrandom(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                    StringRef Name);
  std::optional<AnyValue> callEvent(Function &Callee, CallBase &CB,
                                    ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> callUio(Function &Callee, CallBase &CB,
                                  ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callInet(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callStdioVa(Function &Callee, CallBase &CB,
                                      ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec);
  std::optional<AnyValue> callUnistd(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callScanf(Function &Callee, CallBase &CB,
                                    ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> callWide(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callErr(Function &Callee, CallBase &CB,
                                  ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callIpc(Function &Callee, CallBase &CB,
                                  ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> callMemory(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callSignal(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> callThread(Function &Callee, CallBase &CB,
                                     ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);

  static constexpr int ErrnoOverflow = 75;
  static constexpr int ErrnoNoEnt = 2;
  static constexpr int ErrnoNoMem = 12;
  static constexpr int ErrnoRange = 34;
  static constexpr int ErrnoInvalid = 22;
  static constexpr int ErrnoIlseq = 84;
  static constexpr int ErrnoBadFd = 9;
  static constexpr int ErrnoIo = 5;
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

  std::optional<AnyValue> clockGetTime(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec, bool Time64);

  std::optional<AnyValue> printf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fprintf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> puts(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fputc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fputs(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fwrite(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> putc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> putchar(ArrayRef<AnyValue> Args, ExecutorBase &Exec);

  std::optional<AnyValue> errnoLocation(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec);
  std::optional<AnyValue> strerror(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> perror(ArrayRef<AnyValue> Args, ExecutorBase &Exec);

  std::optional<AnyValue> strlen(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strnlen(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcmp(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strncmp(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcpy(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strncpy(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> stpcpy(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> stpncpy(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcat(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strncat(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strlcpy(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strlcat(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strchr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strrchr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strstr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> memcmp(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> memchr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strdup(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strspn(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcspn(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strpbrk(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strndup(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcoll(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtok(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtokR(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strcasecmp(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> strncasecmp(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec);
  std::optional<AnyValue> memmem(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> memrchr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strsep(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> realloc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);

  std::optional<AnyValue> clock(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> time(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> tzset(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> gettimeofday(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec);
  std::optional<AnyValue> nanosleep(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> sleep(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> usleep(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> clockGetRes(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec);
  std::optional<AnyValue> times(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> clockGetCpuClockId(ArrayRef<AnyValue> Args,
                                             ExecutorBase &Exec);
  std::optional<AnyValue> localtime(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> gmtime(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> localtimeR(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> gmtimeR(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> asctimeR(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ctimeR(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> mktime(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> timegm(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strftime(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> difftime(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> clockNanosleep(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec);
  std::optional<AnyValue> utimensat(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> futimens(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> utime(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> utimes(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> lutimes(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> futimesat(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);

  std::optional<AnyValue> strtol(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtoul(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtoll(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtoull(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtod(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> strtof(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> atoi(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> atol(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> rand(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> srand(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> random(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> srandom(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> abs(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> labs(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> llabs(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> lldiv(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> alignedAlloc(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec);
  std::optional<AnyValue> mallocUsableSize(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec);
  std::optional<AnyValue> posixMemalign(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec);
  std::optional<AnyValue> reallocarray(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec);
  std::optional<AnyValue> getopt(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getoptLong(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> getoptLongOnly(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec);
  std::optional<AnyValue> fcntl(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> sysconf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> uname(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> assertFail(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> snprintf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> sprintf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> asprintf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fopen(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fdopen(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fclose(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fflush(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fileno(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fread(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fgets(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fgetc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getchar(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> feof(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ferror(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> clearerr(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ungetc(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fseek(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ftell(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fseeko(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                 bool Is64);
  std::optional<AnyValue> ftello(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                 bool Is64);
  std::optional<AnyValue> rewind(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> tmpfile(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> setbuf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> setvbuf(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> freopen(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getline(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getdelim(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getenv(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> setenv(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> unsetenv(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> open(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                               bool IsAt = false);
  std::optional<AnyValue> close(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> read(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> write(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> lseek(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                bool Is64 = false);
  std::optional<AnyValue> mmap(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> munmap(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> msync(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> madvise(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> mprotect(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> mremap(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> access(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> unlink(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> unlinkat(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> rename(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getcwd(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> chdir(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getpid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> isatty(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> dup(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ctypeBLoc(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> ctypeTolowerLoc(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec);
  std::optional<AnyValue> ctypeToupperLoc(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec);
  std::optional<AnyValue> ctypeGetMbCurMax(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec);
  std::optional<AnyValue> tolower(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> toupper(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ctypeTest(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                    uint16_t Mask);
  std::optional<AnyValue> isascii(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> toascii(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> mkdir(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> rmdir(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> chmod(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fchmod(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> lchmod(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> umask(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getuid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> geteuid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getgid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getegid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> getppid(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> dup2(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> pipe(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> fsync(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> ftruncate(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec);
  std::optional<AnyValue> truncate(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> readlink(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> readlinkat(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec);
  std::optional<AnyValue> symlink(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> link(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> linkat(ArrayRef<AnyValue> Args, ExecutorBase &Exec);
  std::optional<AnyValue> remove(ArrayRef<AnyValue> Args, ExecutorBase &Exec);

  /// Formats Args[FormatArg..] into \p Output. Returns the number of bytes
  /// written, or std::nullopt after reporting malformed input.
  std::optional<int> formatMessage(ArrayRef<AnyValue> Args, unsigned FormatArg,
                                   ExecutorBase &Exec, std::string &Output);

  std::optional<AnyValue> strto(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                bool Signed, bool LongLong, bool C23 = false);

  std::FILE *getFile(const AnyValue &Arg, ExecutorBase &Exec);
  MemoryObject *getFileObject(const AnyValue &Arg, ExecutorBase &Exec);
  std::optional<int> getHostFd(int GuestFd, ExecutorBase &Exec);
  int registerFd(int HostFd);

  std::optional<uint8_t> loadByte(const AnyValue &Ptr, ExecutorBase &Exec);
  /// Loads \p Size bytes from \p Ptr. If \p AllowUndefined is false, an
  /// uninitialized byte is immediate UB; otherwise it returns std::nullopt so
  /// the caller can propagate poison.
  std::optional<std::vector<uint8_t>> loadBytes(const AnyValue &Ptr,
                                                uint64_t Size,
                                                ExecutorBase &Exec,
                                                bool AllowUndefined = false);
  bool storeBytes(const AnyValue &Ptr, ArrayRef<uint8_t> Bytes,
                  ExecutorBase &Exec);
  void updateFileMappings(int HostFd, uint64_t FileOffset,
                          ArrayRef<uint8_t> Bytes);
  std::optional<std::vector<uint8_t>> readStringUpTo(const AnyValue &Ptr,
                                                     uint64_t Max,
                                                     bool &Terminated,
                                                     ExecutorBase &Exec);
  AnyValue addToPointer(const Pointer &Ptr, uint64_t Offset) const;
  AnyValue nullPointer() const;

  unsigned getSizeTBits() const;
  unsigned getSSizeTBits() const;
  unsigned getOffTBits() const;
  uint64_t getMaxAlign() const;
  int getErrno() const;
  void setErrno(int Value);
  Expected<IntrusiveRefCntPtr<MemoryObject>> allocateString(StringRef Name,
                                                            StringRef Value);

  Expected<IntrusiveRefCntPtr<MemoryObject>>
  allocateStream(StringRef Name, std::FILE *File, int GuestFd);
  Expected<IntrusiveRefCntPtr<MemoryObject>>
  allocateFile(StringRef Name, std::FILE *File, int GuestFd = -1);

  Error seedGlobal(StringRef Name, const IntrusiveRefCntPtr<MemoryObject> &Obj);
  Error seedGlobalValue(StringRef Name, const AnyValue &Value, Type *Ty);
  Error seedIntegerGlobal(StringRef Name, int64_t Value);
  Error seedPointerGlobal(StringRef Name, const AnyValue &Value);
  Error rebuildEnvironment();
  Error initializeCTypes();
  AnyValue findEnvironmentPointer(StringRef Name, ExecutorBase &Exec);

  HostEnvironment &Env;
  Context &Ctx;
  std::string ProgramName;
  std::optional<TargetABI> ABI;
  DenseMap<uint64_t, std::FILE *> Files;
  DenseMap<uint64_t, int> FileFds;
  DenseMap<int, IntrusiveRefCntPtr<MemoryObject>> StrErrorCache;
  IntrusiveRefCntPtr<MemoryObject> StdinObj;
  IntrusiveRefCntPtr<MemoryObject> StdoutObj;
  IntrusiveRefCntPtr<MemoryObject> StderrObj;
  IntrusiveRefCntPtr<MemoryObject> ErrnoObj;
  IntrusiveRefCntPtr<MemoryObject> EnvironObj;
  std::vector<std::string> Environment;
  std::vector<IntrusiveRefCntPtr<MemoryObject>> EnvironmentObjects;
  DenseMap<int, int> Fds;
  struct MmapRegion {
    IntrusiveRefCntPtr<MemoryObject> Object;
    uint64_t Length = 0;
    uint64_t LogicalLength = 0;
    uint64_t FileOffset = 0;
    uint64_t FileDev = 0;
    uint64_t FileIno = 0;
    int OwnedFd = -1;
    bool Shared = false;
    bool WriteBack = false;
  };
  DenseMap<uint64_t, MmapRegion> MmapRegions;
  int NextFd = 3;
  std::optional<Pointer> StrtokNext;
  std::optional<Pointer> GetoptNext;
  int GetoptOptInd = 1;
  int GetoptOptErr = 1;
  int GetoptOptOpt = 0;
  uint32_t RandState = 1;
  DenseMap<uint32_t, AnyValue> ThreadSpecific;
  uint32_t NextThreadKey = 0;
  IntrusiveRefCntPtr<MemoryObject> TmLocalObj;
  IntrusiveRefCntPtr<MemoryObject> TmGmObj;
  IntrusiveRefCntPtr<MemoryObject> DirentBuf;
  DenseMap<uint64_t, void *> Dirs;
  IntrusiveRefCntPtr<MemoryObject> CtypeBTable;
  IntrusiveRefCntPtr<MemoryObject> CtypeLowerTable;
  IntrusiveRefCntPtr<MemoryObject> CtypeUpperTable;
  IntrusiveRefCntPtr<MemoryObject> CtypeBLoc;
  IntrusiveRefCntPtr<MemoryObject> CtypeLowerLoc;
  IntrusiveRefCntPtr<MemoryObject> CtypeUpperLoc;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBC_H
