// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_C_CACHE_H
#define PLLVM_C_CACHE_H

struct CachePair {
  int a;
  int b;
};

int cache_add(int a, int b);

#endif
