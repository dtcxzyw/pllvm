// SPDX-License-Identifier: Apache-2.0
// Macro expressions that overflow or shift out of range have no representable
// value and must be skipped instead of evaluated with undefined behavior.
#define SHIFT_OVERFLOW (1 << 64)
#define NEGATE_OVERFLOW (-(-9223372036854775807 - 1))
#define DIVIDE_OVERFLOW ((-9223372036854775807 - 1) / -1)
#define ADD_OVERFLOW (9223372036854775807 + 1)
