// SPDX-License-Identifier: Apache-2.0
#include "c_types2.h"

int c_global2 = 7;
const int c_const2 = 5;

int point2_sum(struct Point2 p) { return p.x + p.y; }
PointAlias2 point2_alias(PointAlias2 p) { return p; }
handle2 handle2_value(handle2 h) { return h + 1; }
int color2_value(enum Color2 c) { return (int)c; }
int value2_sum(union Value2 v) {
  int total = 0;
  for (int i = 0; i != 8; ++i)
    total += v.bytes[i];
  return total;
}
int msg_ok2(const char *s) {
  return s[0] == 'h' && s[1] == 'e' && s[2] == 'l' && s[3] == 'l' &&
         s[4] == 'o' && s[5] == '\0';
}
