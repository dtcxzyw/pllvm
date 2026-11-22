// SPDX-License-Identifier: Apache-2.0
#include "c-export.h"
int caller(void) { return add(20, 22) == 42 ? 0 : 1; }
