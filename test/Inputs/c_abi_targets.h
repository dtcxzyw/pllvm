// SPDX-License-Identifier: Apache-2.0
struct pair {
  int a;
  int b;
};
struct triple {
  char a;
  char b;
  char c;
};
struct floats {
  float a;
  float b;
  float c;
  float d;
};
struct pair make_pair(struct pair p);
long double ld_identity(long double value);
struct triple make_triple(struct triple t);
struct floats make_floats(struct floats f);
