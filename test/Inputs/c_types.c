// SPDX-License-Identifier: Apache-2.0
#include "c_types.h"
int point_sum(struct Point *p) { return p->x + p->y; }
int flags_value(struct Flags *f) { return (int)(f->a + f->b); }
int union_value(union Value *v) { return v->i; }
