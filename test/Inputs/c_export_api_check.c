// SPDX-License-Identifier: Apache-2.0
#include "api.h"
#include <stdint.h>

int main(void) {
  struct Point p = make_point(20, 22);
  if (sum_point(p) != 42)
    return 1;
  union Number n;
  n.i = 1234567;
  if (number_value(n) != 1234567)
    return 2;
  if (next_color(RED) != GREEN)
    return 3;
  int value = 0;
  handle_t h = next_handle((handle_t)&value);
  if (h != (handle_t)((char *)&value + 1))
    return 4;
  if (api_counter != 5)
    return 5;
  api_counter = 9;
  if (api_counter != 9)
    return 6;
  struct Bits bits = {0};
  bits.a = 5;
  bits.b = 17;
  if (bits_value(bits) != 141)
    return 7;
  return 0;
}
