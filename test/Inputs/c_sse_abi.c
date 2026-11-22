// SPDX-License-Identifier: Apache-2.0
#include "c_sse_abi.h"

struct Float1 make_f1(float a) {
  struct Float1 r = {a};
  return r;
}
struct Float2 make_f2(float a, float b) {
  struct Float2 r = {a, b};
  return r;
}
struct Double2 make_d2(double a, double b) {
  struct Double2 r = {a, b};
  return r;
}
struct Double4 make_d4(double a, double b, double c, double d) {
  struct Double4 r = {a, b, c, d};
  return r;
}
struct Mixed make_mixed(int a, double b) {
  struct Mixed r = {a, b};
  return r;
}
struct Float3 make_f3(float a, float b, float c) {
  struct Float3 r = {a, b, c};
  return r;
}
struct Float4 make_f4(float a, float b, float c, float d) {
  struct Float4 r = {a, b, c, d};
  return r;
}
struct FloatDouble make_fd(float a, double b) {
  struct FloatDouble r = {a, b};
  return r;
}
struct DoubleFloat make_df(double a, float b) {
  struct DoubleFloat r = {a, b};
  return r;
}
struct IntTail make_it(long long a, unsigned char b) {
  struct IntTail r = {a, b};
  return r;
}
struct Bytes12 make_b12(unsigned char base) {
  struct Bytes12 r;
  for (int i = 0; i != 12; ++i)
    r.a[i] = (unsigned char)(base + i);
  return r;
}

float sum_f1(struct Float1 v) { return v.a; }
float sum_f2(struct Float2 v) { return v.a + v.b; }
double sum_d2(struct Double2 v) { return v.a + v.b; }
double sum_d4(struct Double4 v) { return v.a + v.b + v.c + v.d; }
double sum_mixed(struct Mixed v) { return v.a + v.b; }
float sum_f3(struct Float3 v) { return v.a + v.b + v.c; }
float sum_f4(struct Float4 v) { return v.a + v.b + v.c + v.d; }
double sum_fd(struct FloatDouble v) { return v.a + v.b; }
double sum_df(struct DoubleFloat v) { return v.a + v.b; }
long long sum_it(struct IntTail v) { return v.a + v.b; }
unsigned sum_b12(struct Bytes12 v) {
  unsigned total = 0;
  for (int i = 0; i != 12; ++i)
    total += v.a[i];
  return total;
}
