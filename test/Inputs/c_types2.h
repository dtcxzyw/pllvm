// SPDX-License-Identifier: Apache-2.0
struct Point2 {
  int x;
  int y;
};

union Value2 {
  int i;
  unsigned char bytes[8];
};

enum Color2 { RED2 = 1, GREEN2 = 2, BLUE2 = 4 };

typedef struct Point2 PointAlias2;
typedef unsigned long handle2;

extern int c_global2;
extern const int c_const2;

#define C_INT2 42
#define C_CHAR2 'A'
#define C_STRING2 "hello"
#define C_EXPR2 (C_INT2 + 1)

int point2_sum(struct Point2 p);
PointAlias2 point2_alias(PointAlias2 p);
handle2 handle2_value(handle2 h);
int color2_value(enum Color2 c);
int value2_sum(union Value2 v);
int msg_ok2(const char *s);
