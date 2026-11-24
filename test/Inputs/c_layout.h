// SPDX-License-Identifier: Apache-2.0
struct packed_pair {
  char a;
  int b;
} __attribute__((packed));

struct bits {
  unsigned a : 1;
  unsigned b : 3;
  unsigned c : 4;
};

union number_union {
  int i;
  long long l;
};

struct normal_pair {
  char a;
  int b;
};

enum big_enum { BIG_A = 0x100000000LL };

long double ld_identity(long double value);
