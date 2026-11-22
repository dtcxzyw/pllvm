// SPDX-License-Identifier: Apache-2.0
struct Point {
  int x;
  int y;
};
struct S12 {
  int a, b, c;
};
struct S16 {
  long a, b;
};
struct S24 {
  long a, b, c;
};
struct Flags {
  unsigned a : 1;
  unsigned b : 2;
};
union Value {
  int i;
  char c[8];
};
int point_sum(struct Point *p);
int point_sum_byval(struct Point p);
struct S12 make12(int a, int b, int c);
int sum12(struct S12 s);
struct S16 make16(long a, long b);
long sum16(struct S16 s);
struct S24 make24(long a, long b, long c);
long sum24(struct S24 s);
struct Flags make_flags(unsigned a, unsigned b);
unsigned sum_flags(struct Flags f);
union Value make_value(int i);
int sum_value(union Value v);
