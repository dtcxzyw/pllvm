// SPDX-License-Identifier: Apache-2.0
struct Point {
  int x;
  int y;
};
struct Flags {
  unsigned a : 1;
  unsigned b : 2;
};
union Value {
  int i;
  float f;
};
int point_sum(struct Point *p);
int flags_value(struct Flags *f);
int union_value(union Value *v);
