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
def SSizeT : CType;
def OffT : CType;
def Float : CType;
def Double : CType;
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

// int snprintf(char *str, size_t size, const char *format, ...);
def Snprintf : LibcFunc {
  let Name = "snprintf";
  let Return = Int;
  let Params = [Ptr, SizeT, Ptr];
  let VarArg = 1;
}

// int sprintf(char *str, const char *format, ...);
def Sprintf : LibcFunc {
  let Name = "sprintf";
  let Return = Int;
  let Params = [Ptr, Ptr];
  let VarArg = 1;
}

// int asprintf(char **strp, const char *format, ...);
def Asprintf : LibcFunc {
  let Name = "asprintf";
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

// int putc(int c, FILE *stream);
def Putc : LibcFunc {
  let Name = "putc";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int putc_unlocked(int c, FILE *stream);
def PutcUnlocked : LibcFunc {
  let Name = "putc_unlocked";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int fputc_unlocked(int c, FILE *stream);
def FputcUnlocked : LibcFunc {
  let Name = "fputc_unlocked";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int putchar_unlocked(int c);
def PutcharUnlocked : LibcFunc {
  let Name = "putchar_unlocked";
  let Return = Int;
  let Params = [Int];
}

// FILE *fopen(const char *path, const char *mode);
def Fopen : LibcFunc {
  let Name = "fopen";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// FILE *fdopen(int fd, const char *mode);
def Fdopen : LibcFunc {
  let Name = "fdopen";
  let Return = Ptr;
  let Params = [Int, Ptr];
}

// FILE *fopen64(const char *path, const char *mode);
def Fopen64 : LibcFunc {
  let Name = "fopen64";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// FILE *fdopen64(int fd, const char *mode);
def Fdopen64 : LibcFunc {
  let Name = "fdopen64";
  let Return = Ptr;
  let Params = [Int, Ptr];
}

// int fclose(FILE *stream);
def Fclose : LibcFunc {
  let Name = "fclose";
  let Return = Int;
  let Params = [Ptr];
}

// int fflush(FILE *stream);
def Fflush : LibcFunc {
  let Name = "fflush";
  let Return = Int;
  let Params = [Ptr];
}

// int fileno(FILE *stream);
def Fileno : LibcFunc {
  let Name = "fileno";
  let Return = Int;
  let Params = [Ptr];
}

// size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
def Fread : LibcFunc {
  let Name = "fread";
  let Return = SizeT;
  let Params = [Ptr, SizeT, SizeT, Ptr];
}

// char *fgets(char *s, int size, FILE *stream);
def Fgets : LibcFunc {
  let Name = "fgets";
  let Return = Ptr;
  let Params = [Ptr, Int, Ptr];
}

// int fgetc(FILE *stream);
def Fgetc : LibcFunc {
  let Name = "fgetc";
  let Return = Int;
  let Params = [Ptr];
}

// int getc(FILE *stream);
def Getc : LibcFunc {
  let Name = "getc";
  let Return = Int;
  let Params = [Ptr];
}

// int getc_unlocked(FILE *stream);
def GetcUnlocked : LibcFunc {
  let Name = "getc_unlocked";
  let Return = Int;
  let Params = [Ptr];
}

// int fgetc_unlocked(FILE *stream);
def FgetcUnlocked : LibcFunc {
  let Name = "fgetc_unlocked";
  let Return = Int;
  let Params = [Ptr];
}

// int getchar(void);
def Getchar : LibcFunc {
  let Name = "getchar";
  let Return = Int;
}

// int getchar_unlocked(void);
def GetcharUnlocked : LibcFunc {
  let Name = "getchar_unlocked";
  let Return = Int;
}

// int feof(FILE *stream);
def Feof : LibcFunc {
  let Name = "feof";
  let Return = Int;
  let Params = [Ptr];
}

// int ferror(FILE *stream);
def Ferror : LibcFunc {
  let Name = "ferror";
  let Return = Int;
  let Params = [Ptr];
}

// void clearerr(FILE *stream);
def Clearerr : LibcFunc {
  let Name = "clearerr";
  let Return = Void;
  let Params = [Ptr];
}

// int ungetc(int c, FILE *stream);
def Ungetc : LibcFunc {
  let Name = "ungetc";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int *__errno_location(void);
def ErrnoLocation : LibcFunc {
  let Name = "__errno_location";
  let Return = Ptr;
}

// char *strerror(int errnum);
def Strerror : LibcFunc {
  let Name = "strerror";
  let Return = Ptr;
  let Params = [Int];
}

// void perror(const char *s);
def Perror : LibcFunc {
  let Name = "perror";
  let Return = Void;
  let Params = [Ptr];
}

// size_t strlen(const char *s);
def Strlen : LibcFunc {
  let Name = "strlen";
  let Return = SizeT;
  let Params = [Ptr];
}

// size_t strnlen(const char *s, size_t maxlen);
def Strnlen : LibcFunc {
  let Name = "strnlen";
  let Return = SizeT;
  let Params = [Ptr, SizeT];
}

// int strcmp(const char *s1, const char *s2);
def Strcmp : LibcFunc {
  let Name = "strcmp";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int strncmp(const char *s1, const char *s2, size_t n);
def Strncmp : LibcFunc {
  let Name = "strncmp";
  let Return = Int;
  let Params = [Ptr, Ptr, SizeT];
}

// char *strcpy(char *dest, const char *src);
def Strcpy : LibcFunc {
  let Name = "strcpy";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *strncpy(char *dest, const char *src, size_t n);
def Strncpy : LibcFunc {
  let Name = "strncpy";
  let Return = Ptr;
  let Params = [Ptr, Ptr, SizeT];
}

// char *stpcpy(char *dest, const char *src);
def Stpcpy : LibcFunc {
  let Name = "stpcpy";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *stpncpy(char *dest, const char *src, size_t n);
def Stpncpy : LibcFunc {
  let Name = "stpncpy";
  let Return = Ptr;
  let Params = [Ptr, Ptr, SizeT];
}

// char *strcat(char *dest, const char *src);
def Strcat : LibcFunc {
  let Name = "strcat";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *strncat(char *dest, const char *src, size_t n);
def Strncat : LibcFunc {
  let Name = "strncat";
  let Return = Ptr;
  let Params = [Ptr, Ptr, SizeT];
}

// size_t strlcpy(char *dst, const char *src, size_t size);
def Strlcpy : LibcFunc {
  let Name = "strlcpy";
  let Return = SizeT;
  let Params = [Ptr, Ptr, SizeT];
}

// size_t strlcat(char *dst, const char *src, size_t size);
def Strlcat : LibcFunc {
  let Name = "strlcat";
  let Return = SizeT;
  let Params = [Ptr, Ptr, SizeT];
}

// char *strchr(const char *s, int c);
def Strchr : LibcFunc {
  let Name = "strchr";
  let Return = Ptr;
  let Params = [Ptr, Int];
}

// char *strrchr(const char *s, int c);
def Strrchr : LibcFunc {
  let Name = "strrchr";
  let Return = Ptr;
  let Params = [Ptr, Int];
}

// char *strstr(const char *haystack, const char *needle);
def Strstr : LibcFunc {
  let Name = "strstr";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// int memcmp(const void *s1, const void *s2, size_t n);
def Memcmp : LibcFunc {
  let Name = "memcmp";
  let Return = Int;
  let Params = [Ptr, Ptr, SizeT];
}

// void *memchr(const void *s, int c, size_t n);
def Memchr : LibcFunc {
  let Name = "memchr";
  let Return = Ptr;
  let Params = [Ptr, Int, SizeT];
}

// char *strdup(const char *s);
def Strdup : LibcFunc {
  let Name = "strdup";
  let Return = Ptr;
  let Params = [Ptr];
}

// void *realloc(void *ptr, size_t size);
def Realloc : LibcFunc {
  let Name = "realloc";
  let Return = Ptr;
  let Params = [Ptr, SizeT];
}

// clock_t clock(void);
def Clock : LibcFunc {
  let Name = "clock";
  let Return = Long;
}

// time_t time(time_t *t);
def Time : LibcFunc {
  let Name = "time";
  let Return = TimeT;
  let Params = [Ptr];
}

// void tzset(void);
def Tzset : LibcFunc {
  let Name = "tzset";
  let Return = Void;
}

// int gettimeofday(struct timeval *tv, struct timezone *tz);
def GetTimeOfDay : LibcFunc {
  let Name = "gettimeofday";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// long strtol(const char *nptr, char **endptr, int base);
def Strtol : LibcFunc {
  let Name = "strtol";
  let Return = Long;
  let Params = [Ptr, Ptr, Int];
}

// unsigned long strtoul(const char *nptr, char **endptr, int base);
def Strtoul : LibcFunc {
  let Name = "strtoul";
  let Return = Long;
  let Params = [Ptr, Ptr, Int];
}

// long long strtoll(const char *nptr, char **endptr, int base);
def Strtoll : LibcFunc {
  let Name = "strtoll";
  let Return = LongLong;
  let Params = [Ptr, Ptr, Int];
}

// unsigned long long strtoull(const char *nptr, char **endptr, int base);
def Strtoull : LibcFunc {
  let Name = "strtoull";
  let Return = LongLong;
  let Params = [Ptr, Ptr, Int];
}

// intmax_t strtoimax(const char *nptr, char **endptr, int base);
def Strtoimax : LibcFunc {
  let Name = "strtoimax";
  let Return = LongLong;
  let Params = [Ptr, Ptr, Int];
}

// uintmax_t strtoumax(const char *nptr, char **endptr, int base);
def Strtoumax : LibcFunc {
  let Name = "strtoumax";
  let Return = LongLong;
  let Params = [Ptr, Ptr, Int];
}

// int atoi(const char *nptr);
def Atoi : LibcFunc {
  let Name = "atoi";
  let Return = Int;
  let Params = [Ptr];
}

// long atol(const char *nptr);
def Atol : LibcFunc {
  let Name = "atol";
  let Return = Long;
  let Params = [Ptr];
}

// char *getenv(const char *name);
def Getenv : LibcFunc {
  let Name = "getenv";
  let Return = Ptr;
  let Params = [Ptr];
}

// int setenv(const char *name, const char *value, int overwrite);
def Setenv : LibcFunc {
  let Name = "setenv";
  let Return = Int;
  let Params = [Ptr, Ptr, Int];
}

// int unsetenv(const char *name);
def Unsetenv : LibcFunc {
  let Name = "unsetenv";
  let Return = Int;
  let Params = [Ptr];
}

// int open(const char *path, int flags, ...);
def Open : LibcFunc {
  let Name = "open";
  let Return = Int;
  let Params = [Ptr, Int];
  let VarArg = 1;
}

// int open64(const char *path, int flags, ...);
def Open64 : LibcFunc {
  let Name = "open64";
  let Return = Int;
  let Params = [Ptr, Int];
  let VarArg = 1;
}

// int openat(int dirfd, const char *path, int flags, ...);
def Openat : LibcFunc {
  let Name = "openat";
  let Return = Int;
  let Params = [Int, Ptr, Int];
  let VarArg = 1;
}

// int openat64(int dirfd, const char *path, int flags, ...);
def Openat64 : LibcFunc {
  let Name = "openat64";
  let Return = Int;
  let Params = [Int, Ptr, Int];
  let VarArg = 1;
}

// int close(int fd);
def Close : LibcFunc {
  let Name = "close";
  let Return = Int;
  let Params = [Int];
}

// ssize_t read(int fd, void *buf, size_t count);
def Read : LibcFunc {
  let Name = "read";
  let Return = SSizeT;
  let Params = [Int, Ptr, SizeT];
}

// ssize_t write(int fd, const void *buf, size_t count);
def Write : LibcFunc {
  let Name = "write";
  let Return = SSizeT;
  let Params = [Int, Ptr, SizeT];
}

// off_t lseek(int fd, off_t offset, int whence);
def Lseek : LibcFunc {
  let Name = "lseek";
  let Return = OffT;
  let Params = [Int, OffT, Int];
}

// off64_t lseek64(int fd, off64_t offset, int whence);
def Lseek64 : LibcFunc {
  let Name = "lseek64";
  let Return = LongLong;
  let Params = [Int, LongLong, Int];
}

// void *mmap(void *addr, size_t length, int prot, int flags, int fd,
//            off_t offset);
def Mmap : LibcFunc {
  let Name = "mmap";
  let Return = Ptr;
  let Params = [Ptr, SizeT, Int, Int, Int, OffT];
}

// void *mmap64(void *addr, size_t length, int prot, int flags, int fd,
//              off64_t offset);
def Mmap64 : LibcFunc {
  let Name = "mmap64";
  let Return = Ptr;
  let Params = [Ptr, SizeT, Int, Int, Int, LongLong];
}

// int munmap(void *addr, size_t length);
def Munmap : LibcFunc {
  let Name = "munmap";
  let Return = Int;
  let Params = [Ptr, SizeT];
}

// int msync(void *addr, size_t length, int flags);
def Msync : LibcFunc {
  let Name = "msync";
  let Return = Int;
  let Params = [Ptr, SizeT, Int];
}

// int madvise(void *addr, size_t length, int advice);
def Madvise : LibcFunc {
  let Name = "madvise";
  let Return = Int;
  let Params = [Ptr, SizeT, Int];
}

// int mprotect(void *addr, size_t len, int prot);
def Mprotect : LibcFunc {
  let Name = "mprotect";
  let Return = Int;
  let Params = [Ptr, SizeT, Int];
}

// void *mremap(void *old_address, size_t old_size, size_t new_size, int flags,
//              ...);
def Mremap : LibcFunc {
  let Name = "mremap";
  let Return = Ptr;
  let Params = [Ptr, SizeT, SizeT, Int];
  let VarArg = 1;
}

// int access(const char *path, int mode);
def Access : LibcFunc {
  let Name = "access";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int unlink(const char *path);
def Unlink : LibcFunc {
  let Name = "unlink";
  let Return = Int;
  let Params = [Ptr];
}

// int unlinkat(int dirfd, const char *path, int flags);
def Unlinkat : LibcFunc {
  let Name = "unlinkat";
  let Return = Int;
  let Params = [Int, Ptr, Int];
}

// int rename(const char *oldpath, const char *newpath);
def Rename : LibcFunc {
  let Name = "rename";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// char *getcwd(char *buf, size_t size);
def Getcwd : LibcFunc {
  let Name = "getcwd";
  let Return = Ptr;
  let Params = [Ptr, SizeT];
}

// int chdir(const char *path);
def Chdir : LibcFunc {
  let Name = "chdir";
  let Return = Int;
  let Params = [Ptr];
}

// int getpid(void);
def Getpid : LibcFunc {
  let Name = "getpid";
  let Return = Int;
}

// int isatty(int fd);
def Isatty : LibcFunc {
  let Name = "isatty";
  let Return = Int;
  let Params = [Int];
}

// int dup(int fd);
def Dup : LibcFunc {
  let Name = "dup";
  let Return = Int;
  let Params = [Int];
}

// const unsigned short **__ctype_b_loc(void);
def CtypeBLoc : LibcFunc {
  let Name = "__ctype_b_loc";
  let Return = Ptr;
}

// const int **__ctype_tolower_loc(void);
def CtypeTolowerLoc : LibcFunc {
  let Name = "__ctype_tolower_loc";
  let Return = Ptr;
}

// const int **__ctype_toupper_loc(void);
def CtypeToupperLoc : LibcFunc {
  let Name = "__ctype_toupper_loc";
  let Return = Ptr;
}

// size_t __ctype_get_mb_cur_max(void);
def CtypeGetMbCurMax : LibcFunc {
  let Name = "__ctype_get_mb_cur_max";
  let Return = SizeT;
}

// int tolower(int c);
def Tolower : LibcFunc {
  let Name = "tolower";
  let Return = Int;
  let Params = [Int];
}

// int toupper(int c);
def Toupper : LibcFunc {
  let Name = "toupper";
  let Return = Int;
  let Params = [Int];
}

// int isalpha(int c);
def Isalpha : LibcFunc {
  let Name = "isalpha";
  let Return = Int;
  let Params = [Int];
}

// int isdigit(int c);
def Isdigit : LibcFunc {
  let Name = "isdigit";
  let Return = Int;
  let Params = [Int];
}

// int isspace(int c);
def Isspace : LibcFunc {
  let Name = "isspace";
  let Return = Int;
  let Params = [Int];
}

// int isupper(int c);
def Isupper : LibcFunc {
  let Name = "isupper";
  let Return = Int;
  let Params = [Int];
}

// int islower(int c);
def Islower : LibcFunc {
  let Name = "islower";
  let Return = Int;
  let Params = [Int];
}

// int isalnum(int c);
def Isalnum : LibcFunc {
  let Name = "isalnum";
  let Return = Int;
  let Params = [Int];
}

// int isxdigit(int c);
def Isxdigit : LibcFunc {
  let Name = "isxdigit";
  let Return = Int;
  let Params = [Int];
}

// int ispunct(int c);
def Ispunct : LibcFunc {
  let Name = "ispunct";
  let Return = Int;
  let Params = [Int];
}

// int isprint(int c);
def Isprint : LibcFunc {
  let Name = "isprint";
  let Return = Int;
  let Params = [Int];
}

// int isgraph(int c);
def Isgraph : LibcFunc {
  let Name = "isgraph";
  let Return = Int;
  let Params = [Int];
}

// int iscntrl(int c);
def Iscntrl : LibcFunc {
  let Name = "iscntrl";
  let Return = Int;
  let Params = [Int];
}

// int isblank(int c);
def Isblank : LibcFunc {
  let Name = "isblank";
  let Return = Int;
  let Params = [Int];
}

// int isascii(int c);
def Isascii : LibcFunc {
  let Name = "isascii";
  let Return = Int;
  let Params = [Int];
}

// int toascii(int c);
def Toascii : LibcFunc {
  let Name = "toascii";
  let Return = Int;
  let Params = [Int];
}

// int nanosleep(const struct timespec *req, struct timespec *rem);
def Nanosleep : LibcFunc {
  let Name = "nanosleep";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// unsigned int sleep(unsigned int seconds);
def Sleep : LibcFunc {
  let Name = "sleep";
  let Return = Int;
  let Params = [Int];
}

// int usleep(useconds_t usec);
def Usleep : LibcFunc {
  let Name = "usleep";
  let Return = Int;
  let Params = [Int];
}

// int clock_getres(clockid_t clockid, struct timespec *res);
def ClockGetRes : LibcFunc {
  let Name = "clock_getres";
  let Return = Int;
  let Params = [ClockIdT, Ptr];
}

// clock_t times(struct tms *buf);
def Times : LibcFunc {
  let Name = "times";
  let Return = Long;
  let Params = [Ptr];
}

// int clock_getcpuclockid(pid_t pid, clockid_t *clock_id);
def ClockGetCpuClockId : LibcFunc {
  let Name = "clock_getcpuclockid";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int fseek(FILE *stream, long offset, int whence);
def Fseek : LibcFunc {
  let Name = "fseek";
  let Return = Int;
  let Params = [Ptr, Long, Int];
}

// long ftell(FILE *stream);
def Ftell : LibcFunc {
  let Name = "ftell";
  let Return = Long;
  let Params = [Ptr];
}

// int fseeko(FILE *stream, off_t offset, int whence);
def Fseeko : LibcFunc {
  let Name = "fseeko";
  let Return = Int;
  let Params = [Ptr, OffT, Int];
}

// int fseeko64(FILE *stream, off64_t offset, int whence);
def Fseeko64 : LibcFunc {
  let Name = "fseeko64";
  let Return = Int;
  let Params = [Ptr, LongLong, Int];
}

// off_t ftello(FILE *stream);
def Ftello : LibcFunc {
  let Name = "ftello";
  let Return = OffT;
  let Params = [Ptr];
}

// off64_t ftello64(FILE *stream);
def Ftello64 : LibcFunc {
  let Name = "ftello64";
  let Return = LongLong;
  let Params = [Ptr];
}

// void rewind(FILE *stream);
def Rewind : LibcFunc {
  let Name = "rewind";
  let Return = Void;
  let Params = [Ptr];
}

// void setbuf(FILE *stream, char *buf);
def Setbuf : LibcFunc {
  let Name = "setbuf";
  let Return = Void;
  let Params = [Ptr, Ptr];
}

// int setvbuf(FILE *stream, char *buf, int mode, size_t size);
def Setvbuf : LibcFunc {
  let Name = "setvbuf";
  let Return = Int;
  let Params = [Ptr, Ptr, Int, SizeT];
}

// FILE *freopen(const char *path, const char *mode, FILE *stream);
def Freopen : LibcFunc {
  let Name = "freopen";
  let Return = Ptr;
  let Params = [Ptr, Ptr, Ptr];
}

// FILE *freopen64(const char *path, const char *mode, FILE *stream);
def Freopen64 : LibcFunc {
  let Name = "freopen64";
  let Return = Ptr;
  let Params = [Ptr, Ptr, Ptr];
}

// ssize_t getline(char **lineptr, size_t *n, FILE *stream);
def Getline : LibcFunc {
  let Name = "getline";
  let Return = SSizeT;
  let Params = [Ptr, Ptr, Ptr];
}

// ssize_t getdelim(char **lineptr, size_t *n, int delim, FILE *stream);
def Getdelim : LibcFunc {
  let Name = "getdelim";
  let Return = SSizeT;
  let Params = [Ptr, Ptr, Int, Ptr];
}

// char *strtok(char *str, const char *delim);
def Strtok : LibcFunc {
  let Name = "strtok";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *strtok_r(char *str, const char *delim, char **saveptr);
def StrtokR : LibcFunc {
  let Name = "strtok_r";
  let Return = Ptr;
  let Params = [Ptr, Ptr, Ptr];
}

// int strcasecmp(const char *s1, const char *s2);
def Strcasecmp : LibcFunc {
  let Name = "strcasecmp";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int strncasecmp(const char *s1, const char *s2, size_t n);
def Strncasecmp : LibcFunc {
  let Name = "strncasecmp";
  let Return = Int;
  let Params = [Ptr, Ptr, SizeT];
}

// void *memmem(const void *haystack, size_t haystacklen,
//              const void *needle, size_t needlelen);
def Memmem : LibcFunc {
  let Name = "memmem";
  let Return = Ptr;
  let Params = [Ptr, SizeT, Ptr, SizeT];
}

// void *memrchr(const void *s, int c, size_t n);
def Memrchr : LibcFunc {
  let Name = "memrchr";
  let Return = Ptr;
  let Params = [Ptr, Int, SizeT];
}

// char *strsep(char **stringp, const char *delim);
def Strsep : LibcFunc {
  let Name = "strsep";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// int rand(void);
def Rand : LibcFunc {
  let Name = "rand";
  let Return = Int;
}

// void srand(unsigned int seed);
def Srand : LibcFunc {
  let Name = "srand";
  let Return = Void;
  let Params = [Int];
}

// long random(void);
def Random : LibcFunc {
  let Name = "random";
  let Return = Long;
}

// void srandom(unsigned int seed);
def Srandom : LibcFunc {
  let Name = "srandom";
  let Return = Void;
  let Params = [Int];
}

// int abs(int j);
def Abs : LibcFunc {
  let Name = "abs";
  let Return = Int;
  let Params = [Int];
}

// long labs(long j);
def Labs : LibcFunc {
  let Name = "labs";
  let Return = Long;
  let Params = [Long];
}

// long long llabs(long long j);
def Llabs : LibcFunc {
  let Name = "llabs";
  let Return = LongLong;
  let Params = [LongLong];
}

// void *aligned_alloc(size_t alignment, size_t size);
def AlignedAlloc : LibcFunc {
  let Name = "aligned_alloc";
  let Return = Ptr;
  let Params = [SizeT, SizeT];
}

// size_t malloc_usable_size(void *ptr);
def MallocUsableSize : LibcFunc {
  let Name = "malloc_usable_size";
  let Return = SizeT;
  let Params = [Ptr];
}

// FILE *tmpfile(void);
def Tmpfile : LibcFunc {
  let Name = "tmpfile";
  let Return = Ptr;
}

// FILE *tmpfile64(void);
def Tmpfile64 : LibcFunc {
  let Name = "tmpfile64";
  let Return = Ptr;
}

// int posix_memalign(void **memptr, size_t alignment, size_t size);
def PosixMemalign : LibcFunc {
  let Name = "posix_memalign";
  let Return = Int;
  let Params = [Ptr, SizeT, SizeT];
}

// void *reallocarray(void *ptr, size_t nmemb, size_t size);
def Reallocarray : LibcFunc {
  let Name = "reallocarray";
  let Return = Ptr;
  let Params = [Ptr, SizeT, SizeT];
}

// int getopt(int argc, char *const argv[], const char *optstring);
def Getopt : LibcFunc {
  let Name = "getopt";
  let Return = Int;
  let Params = [Int, Ptr, Ptr];
}

// int getopt_long(int argc, char *const argv[], const char *optstring,
//                 const struct option *longopts, int *longindex);
def GetoptLong : LibcFunc {
  let Name = "getopt_long";
  let Return = Int;
  let Params = [Int, Ptr, Ptr, Ptr, Ptr];
}

// int getopt_long_only(int argc, char *const argv[], const char *optstring,
//                      const struct option *longopts, int *longindex);
def GetoptLongOnly : LibcFunc {
  let Name = "getopt_long_only";
  let Return = Int;
  let Params = [Int, Ptr, Ptr, Ptr, Ptr];
}

// struct tm *localtime(const time_t *timep);
def Localtime : LibcFunc {
  let Name = "localtime";
  let Return = Ptr;
  let Params = [Ptr];
}

// struct tm *gmtime(const time_t *timep);
def Gmtime : LibcFunc {
  let Name = "gmtime";
  let Return = Ptr;
  let Params = [Ptr];
}

// struct tm *localtime_r(const time_t *timep, struct tm *result);
def LocaltimeR : LibcFunc {
  let Name = "localtime_r";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// struct tm *gmtime_r(const time_t *timep, struct tm *result);
def GmtimeR : LibcFunc {
  let Name = "gmtime_r";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *asctime_r(const struct tm *tm, char *buf);
def AsctimeR : LibcFunc {
  let Name = "asctime_r";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *ctime_r(const time_t *timep, char *buf);
def CtimeR : LibcFunc {
  let Name = "ctime_r";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// time_t mktime(struct tm *tm);
def Mktime : LibcFunc {
  let Name = "mktime";
  let Return = TimeT;
  let Params = [Ptr];
}

// time_t timegm(struct tm *tm);
def Timegm : LibcFunc {
  let Name = "timegm";
  let Return = TimeT;
  let Params = [Ptr];
}

// size_t strftime(char *s, size_t max, const char *format, const struct tm
// *tm);
def Strftime : LibcFunc {
  let Name = "strftime";
  let Return = SizeT;
  let Params = [Ptr, SizeT, Ptr, Ptr];
}

// double difftime(time_t time1, time_t time0);
def Difftime : LibcFunc {
  let Name = "difftime";
  let Return = Double;
  let Params = [TimeT, TimeT];
}

// int clock_nanosleep(clockid_t clockid, int flags,
//                     const struct timespec *request,
//                     struct timespec *remain);
def ClockNanosleep : LibcFunc {
  let Name = "clock_nanosleep";
  let Return = Int;
  let Params = [ClockIdT, Int, Ptr, Ptr];
}

// int utimensat(int dirfd, const char *pathname,
//               const struct timespec times[2], int flags);
def Utimensat : LibcFunc {
  let Name = "utimensat";
  let Return = Int;
  let Params = [Int, Ptr, Ptr, Int];
}

// int utime(const char *filename, const struct utimbuf *times);
def Utime : LibcFunc {
  let Name = "utime";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int utimes(const char *filename, const struct timeval times[2]);
def Utimes : LibcFunc {
  let Name = "utimes";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int lutimes(const char *filename, const struct timeval times[2]);
def Lutimes : LibcFunc {
  let Name = "lutimes";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int futimesat(int dirfd, const char *pathname,
//               const struct timeval times[2]);
def Futimesat : LibcFunc {
  let Name = "futimesat";
  let Return = Int;
  let Params = [Int, Ptr, Ptr];
}

// int futimens(int fd, const struct timespec times[2]);
def Futimens : LibcFunc {
  let Name = "futimens";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int fcntl(int fd, int cmd, ...);
def Fcntl : LibcFunc {
  let Name = "fcntl";
  let Return = Int;
  let Params = [Int, Int];
  let VarArg = 1;
}

// int fcntl64(int fd, int cmd, ...);
def Fcntl64 : LibcFunc {
  let Name = "fcntl64";
  let Return = Int;
  let Params = [Int, Int];
  let VarArg = 1;
}

// long sysconf(int name);
def Sysconf : LibcFunc {
  let Name = "sysconf";
  let Return = Long;
  let Params = [Int];
}

// int uname(struct utsname *buf);
def Uname : LibcFunc {
  let Name = "uname";
  let Return = Int;
  let Params = [Ptr];
}

// void __assert_fail(const char *assertion, const char *file,
//                   unsigned int line, const char *function);
def AssertFail : LibcFunc {
  let Name = "__assert_fail";
  let Return = Void;
  let Params = [Ptr, Ptr, Int, Ptr];
}

// int mkdir(const char *path, mode_t mode);
def Mkdir : LibcFunc {
  let Name = "mkdir";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int rmdir(const char *path);
def Rmdir : LibcFunc {
  let Name = "rmdir";
  let Return = Int;
  let Params = [Ptr];
}

// int chmod(const char *path, mode_t mode);
def Chmod : LibcFunc {
  let Name = "chmod";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int lchmod(const char *path, mode_t mode);
def Lchmod : LibcFunc {
  let Name = "lchmod";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int fchmod(int fd, mode_t mode);
def Fchmod : LibcFunc {
  let Name = "fchmod";
  let Return = Int;
  let Params = [Int, Int];
}

// mode_t umask(mode_t mask);
def Umask : LibcFunc {
  let Name = "umask";
  let Return = Int;
  let Params = [Int];
}

// uid_t getuid(void);
def Getuid : LibcFunc {
  let Name = "getuid";
  let Return = Int;
}

// uid_t geteuid(void);
def Geteuid : LibcFunc {
  let Name = "geteuid";
  let Return = Int;
}

// gid_t getgid(void);
def Getgid : LibcFunc {
  let Name = "getgid";
  let Return = Int;
}

// gid_t getegid(void);
def Getegid : LibcFunc {
  let Name = "getegid";
  let Return = Int;
}

// pid_t getppid(void);
def Getppid : LibcFunc {
  let Name = "getppid";
  let Return = Int;
}

// int dup2(int oldfd, int newfd);
def Dup2 : LibcFunc {
  let Name = "dup2";
  let Return = Int;
  let Params = [Int, Int];
}

// int pipe(int pipefd[2]);
def Pipe : LibcFunc {
  let Name = "pipe";
  let Return = Int;
  let Params = [Ptr];
}

// int fsync(int fd);
def Fsync : LibcFunc {
  let Name = "fsync";
  let Return = Int;
  let Params = [Int];
}

// int ftruncate(int fd, off_t length);
def Ftruncate : LibcFunc {
  let Name = "ftruncate";
  let Return = Int;
  let Params = [Int, OffT];
}

// int ftruncate64(int fd, off64_t length);
def Ftruncate64 : LibcFunc {
  let Name = "ftruncate64";
  let Return = Int;
  let Params = [Int, LongLong];
}

// int truncate(const char *path, off_t length);
def Truncate : LibcFunc {
  let Name = "truncate";
  let Return = Int;
  let Params = [Ptr, OffT];
}

// ssize_t readlink(const char *path, char *buf, size_t bufsiz);
def Readlink : LibcFunc {
  let Name = "readlink";
  let Return = SSizeT;
  let Params = [Ptr, Ptr, SizeT];
}

// ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz);
def Readlinkat : LibcFunc {
  let Name = "readlinkat";
  let Return = SSizeT;
  let Params = [Int, Ptr, Ptr, SizeT];
}

// int symlink(const char *target, const char *linkpath);
def Symlink : LibcFunc {
  let Name = "symlink";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int link(const char *oldpath, const char *newpath);
def Link : LibcFunc {
  let Name = "link";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int linkat(int olddirfd, const char *oldpath, int newdirfd,
//            const char *newpath, int flags);
def Linkat : LibcFunc {
  let Name = "linkat";
  let Return = Int;
  let Params = [Int, Ptr, Int, Ptr, Int];
}

// int remove(const char *path);
def Remove : LibcFunc {
  let Name = "remove";
  let Return = Int;
  let Params = [Ptr];
}

// double strtod(const char *nptr, char **endptr);
def Strtod : LibcFunc {
  let Name = "strtod";
  let Return = Double;
  let Params = [Ptr, Ptr];
}

// float strtof(const char *nptr, char **endptr);
def Strtof : LibcFunc {
  let Name = "strtof";
  let Return = Float;
  let Params = [Ptr, Ptr];
}

// size_t strspn(const char *s, const char *accept);
def Strspn : LibcFunc {
  let Name = "strspn";
  let Return = SizeT;
  let Params = [Ptr, Ptr];
}

// size_t strcspn(const char *s, const char *reject);
def Strcspn : LibcFunc {
  let Name = "strcspn";
  let Return = SizeT;
  let Params = [Ptr, Ptr];
}

// char *strpbrk(const char *s, const char *accept);
def Strpbrk : LibcFunc {
  let Name = "strpbrk";
  let Return = Ptr;
  let Params = [Ptr, Ptr];
}

// char *strndup(const char *s, size_t n);
def Strndup : LibcFunc {
  let Name = "strndup";
  let Return = Ptr;
  let Params = [Ptr, SizeT];
}

// int strcoll(const char *s1, const char *s2);
def Strcoll : LibcFunc {
  let Name = "strcoll";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// Single-threaded pthread shims used by libraries that link pthreads
// unconditionally. Thread creation and condition variables are intentionally
// not implemented.
//
// pthread_t pthread_self(void);
def PthreadSelf : LibcFunc {
  let Name = "pthread_self";
  let Return = Long;
  let Params = [];
}

// int pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
def PthreadKeyCreate : LibcFunc {
  let Name = "pthread_key_create";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int pthread_key_delete(pthread_key_t key);
def PthreadKeyDelete : LibcFunc {
  let Name = "pthread_key_delete";
  let Return = Int;
  let Params = [Int];
}

// void *pthread_getspecific(pthread_key_t key);
def PthreadGetSpecific : LibcFunc {
  let Name = "pthread_getspecific";
  let Return = Ptr;
  let Params = [Int];
}

// int pthread_setspecific(pthread_key_t key, const void *value);
def PthreadSetSpecific : LibcFunc {
  let Name = "pthread_setspecific";
  let Return = Int;
  let Params = [Int, Ptr];
}

// int pthread_mutexattr_init(pthread_mutexattr_t *attr);
def PthreadMutexAttrInit : LibcFunc {
  let Name = "pthread_mutexattr_init";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutexattr_destroy(pthread_mutexattr_t *attr);
def PthreadMutexAttrDestroy : LibcFunc {
  let Name = "pthread_mutexattr_destroy";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutexattr_setpshared(pthread_mutexattr_t *attr, int pshared);
def PthreadMutexAttrSetPshared : LibcFunc {
  let Name = "pthread_mutexattr_setpshared";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int pthread_mutexattr_setrobust(pthread_mutexattr_t *attr, int robustness);
def PthreadMutexAttrSetRobust : LibcFunc {
  let Name = "pthread_mutexattr_setrobust";
  let Return = Int;
  let Params = [Ptr, Int];
}

// int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
def PthreadMutexInit : LibcFunc {
  let Name = "pthread_mutex_init";
  let Return = Int;
  let Params = [Ptr, Ptr];
}

// int pthread_mutex_destroy(pthread_mutex_t *mutex);
def PthreadMutexDestroy : LibcFunc {
  let Name = "pthread_mutex_destroy";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutex_lock(pthread_mutex_t *mutex);
def PthreadMutexLock : LibcFunc {
  let Name = "pthread_mutex_lock";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutex_trylock(pthread_mutex_t *mutex);
def PthreadMutexTrylock : LibcFunc {
  let Name = "pthread_mutex_trylock";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutex_unlock(pthread_mutex_t *mutex);
def PthreadMutexUnlock : LibcFunc {
  let Name = "pthread_mutex_unlock";
  let Return = Int;
  let Params = [Ptr];
}

// int pthread_mutex_consistent(pthread_mutex_t *mutex);
def PthreadMutexConsistent : LibcFunc {
  let Name = "pthread_mutex_consistent";
  let Return = Int;
  let Params = [Ptr];
}
