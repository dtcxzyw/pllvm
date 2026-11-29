// SPDX-License-Identifier: Apache-2.0
// Aggregates whose coerced ABI type has the same shape as the logical struct
// are still split into one argument per element by clang.
// NOLINTNEXTLINE
struct two_doubles {
  double A;
  double B;
};

// NOLINTNEXTLINE
struct mixed_floats {
  double A;
  float B;
};

// NOLINTNEXTLINE
struct two_doubles split_doubles(struct two_doubles s);
// NOLINTNEXTLINE
struct mixed_floats split_mixed(struct mixed_floats s);
// NOLINTNEXTLINE
double _Complex complex_id(double _Complex z);
