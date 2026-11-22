// SPDX-License-Identifier: Apache-2.0
#include "c_sse_abi.h"

int main(void) {
  struct Float1 f1 = make_f1(1.5f);
  struct Float2 f2 = make_f2(1.5f, 2.25f);
  struct Double2 d2 = make_d2(1.5, 2.25);
  struct Double4 d4 = make_d4(1.5, 2.25, 3.0, 4.0);
  struct Mixed mixed = make_mixed(7, 0.5);
  struct Float3 f3 = make_f3(1.0f, 2.0f, 3.0f);
  struct Float4 f4 = make_f4(1.0f, 2.0f, 3.0f, 4.0f);
  struct FloatDouble fd = make_fd(1.5f, 2.25);
  struct DoubleFloat df = make_df(1.5, 2.25f);
  struct IntTail it = make_it(10, 3);
  struct Bytes12 b12 = make_b12(1);

  int total = (int)sum_f1(f1);
  total += (int)sum_f2(f2);
  total += (int)sum_d2(d2);
  total += (int)sum_d4(d4);
  total += (int)sum_mixed(mixed);
  total += (int)sum_f3(f3);
  total += (int)sum_f4(f4);
  total += (int)sum_fd(fd);
  total += (int)sum_df(df);
  total += (int)sum_it(it);
  total += (int)sum_b12(b12);
  return total;
}
