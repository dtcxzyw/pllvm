// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_C_DUPLICATE_B_H
#define PLLVM_C_DUPLICATE_B_H

int dupValue(int X);
extern int DupGlobal;

struct DupPair {
  int X;
  int Y;
};

struct DupPair dupPair(struct DupPair P);

#endif
