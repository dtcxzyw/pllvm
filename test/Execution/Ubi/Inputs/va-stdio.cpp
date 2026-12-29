// SPDX-License-Identifier: Apache-2.0
typedef __builtin_va_list va_list;

extern "C" {
int printf(const char *, ...);
int vprintf(const char *, va_list);
int snprintf(char *, unsigned long, const char *, ...);
int vsnprintf(char *, unsigned long, const char *, va_list);
int vsscanf(const char *, const char *, va_list);
}

static int sum(int N, ...) {
  va_list Ap;
  __builtin_va_start(Ap, N);
  int S = 0;
  for (int I = 0; I < N; ++I)
    S += __builtin_va_arg(Ap, int);
  __builtin_va_end(Ap);
  return S;
}

static double dsum(int N, ...) {
  va_list Ap;
  __builtin_va_start(Ap, N);
  double S = 0;
  for (int I = 0; I < N; ++I)
    S += __builtin_va_arg(Ap, double);
  __builtin_va_end(Ap);
  return S;
}

static long double ldsum(int N, ...) {
  va_list Ap;
  __builtin_va_start(Ap, N);
  long double S = 0;
  for (int I = 0; I < N; ++I)
    S += __builtin_va_arg(Ap, long double);
  __builtin_va_end(Ap);
  return S;
}

static int vcopy(int N, ...) {
  va_list Ap, Ap2;
  __builtin_va_start(Ap, N);
  __builtin_va_copy(Ap2, Ap);
  int A = __builtin_va_arg(Ap, int);
  int B = __builtin_va_arg(Ap2, int);
  __builtin_va_end(Ap);
  __builtin_va_end(Ap2);
  return A + B;
}

namespace {
struct Pair {
  int A;
  double B;
};
} // namespace

static struct Pair getPair(int N, ...) {
  va_list Ap;
  __builtin_va_start(Ap, N);
  struct Pair P = __builtin_va_arg(Ap, struct Pair);
  __builtin_va_end(Ap);
  return P;
}

static int myvprintf(const char *Fmt, ...) {
  va_list Ap;
  __builtin_va_start(Ap, Fmt);
  int R = vprintf(Fmt, Ap);
  __builtin_va_end(Ap);
  return R;
}

static int myvsnprintf(char *Buf, unsigned long N, const char *Fmt, ...) {
  va_list Ap;
  __builtin_va_start(Ap, Fmt);
  int R = vsnprintf(Buf, N, Fmt, Ap);
  __builtin_va_end(Ap);
  return R;
}

static int myvsscanf(const char *S, const char *Fmt, ...) {
  va_list Ap;
  __builtin_va_start(Ap, Fmt);
  int R = vsscanf(S, Fmt, Ap);
  __builtin_va_end(Ap);
  return R;
}

int main(void) {
  char Buf[64];
  int Sn = snprintf(Buf, sizeof(Buf), "%d %s %.2f", 42, "hi", 3.5);
  struct Pair Expected = {7, 2.5};
  struct Pair P = getPair(1, Expected);
  int A = 0, B = 0;
  double D = 0;
  int Scan = myvsscanf("12 34 1.5", "%d %d %lf", &A, &B, &D);
  printf("sum=%d dsum=%.1f ld=%.2f vc=%d pair=%d,%.1f sn=%d buf=[%s] "
         "scan=%d,%d,%d,%.1f\n",
         sum(4, 1, 2, 3, 4), dsum(3, 1.0, 2.5, 3.5),
         (double)ldsum(2, 1.25L, 2.5L), vcopy(2, 10, 20), P.A, P.B, Sn, Buf,
         Scan, A, B, D);
  int Vn = myvsnprintf(Buf, sizeof(Buf), "%s %d %.1f", "vs", 9, 1.5);
  printf("vsn=%d [%s]\n", Vn, Buf);
  int Vp = myvprintf("vp %d %s\n", 5, "ok");
  printf("vp_ret=%d\n", Vp);
  return 0;
}
