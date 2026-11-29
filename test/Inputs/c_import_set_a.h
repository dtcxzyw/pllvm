// SPDX-License-Identifier: Apache-2.0
// Imported by a separate importC statement in importc-cache-header-sets.test.
// It reuses the tag of c_import_set_b.h so the two headers cannot be parsed as
// one translation unit, while each is valid on its own.
struct Set {
  int X;
};
