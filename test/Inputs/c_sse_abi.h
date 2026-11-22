// SPDX-License-Identifier: Apache-2.0
struct Float1 {
  float a;
};
struct Float2 {
  float a, b;
};
struct Double2 {
  double a, b;
};
struct Double4 {
  double a, b, c, d;
};
struct Mixed {
  int a;
  double b;
};
struct Float3 {
  float a, b, c;
};
struct Float4 {
  float a, b, c, d;
};
struct FloatDouble {
  float a;
  double b;
};
struct DoubleFloat {
  double a;
  float b;
};
struct IntTail {
  long long a;
  unsigned char b;
};
struct Bytes12 {
  unsigned char a[12];
};

struct Float1 make_f1(float a);
struct Float2 make_f2(float a, float b);
struct Double2 make_d2(double a, double b);
struct Double4 make_d4(double a, double b, double c, double d);
struct Mixed make_mixed(int a, double b);
struct Float3 make_f3(float a, float b, float c);
struct Float4 make_f4(float a, float b, float c, float d);
struct FloatDouble make_fd(float a, double b);
struct DoubleFloat make_df(double a, float b);
struct IntTail make_it(long long a, unsigned char b);
struct Bytes12 make_b12(unsigned char base);

float sum_f1(struct Float1 v);
float sum_f2(struct Float2 v);
double sum_d2(struct Double2 v);
double sum_d4(struct Double4 v);
double sum_mixed(struct Mixed v);
float sum_f3(struct Float3 v);
float sum_f4(struct Float4 v);
double sum_fd(struct FloatDouble v);
double sum_df(struct DoubleFloat v);
long long sum_it(struct IntTail v);
unsigned sum_b12(struct Bytes12 v);
