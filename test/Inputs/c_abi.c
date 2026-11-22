// SPDX-License-Identifier: Apache-2.0
#include "c_abi.h"
int point_sum(struct Point *p) { return p->x + p->y; }
int point_sum_byval(struct Point p) { return p.x + p.y; }
struct S12 make12(int a, int b, int c) {
  struct S12 s = {a, b, c};
  return s;
}
int sum12(struct S12 s) { return s.a + s.b + s.c; }
struct S16 make16(long a, long b) {
  struct S16 s = {a, b};
  return s;
}
long sum16(struct S16 s) { return s.a + s.b; }
struct S24 make24(long a, long b, long c) {
  struct S24 s = {a, b, c};
  return s;
}
long sum24(struct S24 s) { return s.a + s.b + s.c; }
struct Flags make_flags(unsigned a, unsigned b) {
  struct Flags f = {a, b};
  return f;
}
unsigned sum_flags(struct Flags f) { return f.a + f.b; }
union Value make_value(int i) {
  union Value v;
  v.c[0] = i;
  return v;
}
int sum_value(union Value v) { return v.i; }
