// SPDX-License-Identifier: Apache-2.0
#include "aggregate.h"
#include <stdint.h>

int main(void) {
  struct F2 f2 = make_f2_exported(1.5f, 2.25f);
  struct D2 d2 = make_d2(1.5, 2.25);
  struct M m = make_m(7, 0.5);
  struct F3 f3 = make_f3(1.0f, 2.0f, 3.0f);
  struct I i = make_i(10, 3);
  struct Big b = make_big(4, 5, 6);
  int total = (int)sum_f2(f2);
  total += (int)sum_d2(d2);
  total += (int)sum_m(m);
  total += (int)sum_f3(f3);
  total += (int)sum_i(i);
  total += (int)sum_big(b);
  return total;
}
