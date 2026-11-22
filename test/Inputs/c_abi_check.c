// SPDX-License-Identifier: Apache-2.0
#include "c_abi.h"
int main(void) {
  struct Point p = {20, 22};
  struct S12 s12 = make12(1, 2, 3);
  struct S16 s16 = make16(4, 5);
  struct S24 s24 = make24(6, 7, 8);
  struct Flags f = make_flags(1, 2);
  union Value v = make_value(42);
  return point_sum_byval(p) + sum12(s12) + (int)sum16(s16) + (int)sum24(s24) +
         (int)sum_flags(f) + sum_value(v);
}
