// SPDX-License-Identifier: Apache-2.0
extern int CScopeValue;
#if 0
[
Marker
[
#endif
extern int takeValue(int V);
static inline int useValue(void) { return takeValue(::CScopeValue); }
