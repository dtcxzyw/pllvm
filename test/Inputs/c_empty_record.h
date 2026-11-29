// SPDX-License-Identifier: Apache-2.0
// An empty record is passed and returned as nothing by the C ABI.
struct Empty {};

// NOLINTNEXTLINE
struct Empty empty_ret(void);
// NOLINTNEXTLINE
struct Empty empty_id(struct Empty e);
