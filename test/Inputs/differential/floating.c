// SPDX-License-Identifier: Apache-2.0
#include <math.h>

int main(void) {
  double a = 1.0 / 3.0;
  double b = -0.0;
  double c = 0.0;
  double d = fmod(5.5, 2.0);
  double e = ceil(2.1);
  double f = trunc(-2.9);
  return !(a > 0.333 && a < 0.334 && signbit(b) && !signbit(c) && d == 1.5 &&
           e == 3.0 && f == -2.0);
}
