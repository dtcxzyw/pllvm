// SPDX-License-Identifier: Apache-2.0
#include <stdatomic.h>

int main(void) {
  atomic_int x = 0;
  int old = atomic_fetch_add(&x, 1);
  int value = atomic_load(&x);
  atomic_store(&x, 5);
  int expected = 5;
  int exchanged = atomic_compare_exchange_strong(&x, &expected, 6);
  int final = atomic_load(&x);
  return !(old == 0 && value == 1 && exchanged && final == 6);
}
