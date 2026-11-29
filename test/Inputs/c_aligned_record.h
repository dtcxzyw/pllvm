// SPDX-License-Identifier: Apache-2.0
// A record with a requested alignment above 16 bytes must keep it.
struct Aligned {
  char C;
} __attribute__((aligned(32)));

struct Holder {
  struct Aligned A;
  char D;
};
