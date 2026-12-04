/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "audit_workgroup_under_test.h"
int main(void)
{
   const uint32_t sizes[][3] = {
      {UINT32_MAX, UINT32_MAX, UINT32_MAX}, {256, 256, 256},
      {1, 0, 1}, {1, 1, 0}, {257, 1, 1}, {16, 16, 2},
   };
   for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
      assert(!rd_subgroup_workgroup_valid(0, sizes[i], 256));
   const uint32_t valid[3] = {16, 16, 1};
   assert(rd_subgroup_workgroup_valid(0, valid, 256));
   /* This product is used only after the production validator succeeds. */
   uint64_t count = 1;
   for (unsigned i = 0; i < 3; i++) count *= valid[i];
   assert(count == 256);
   const uint32_t depth64[3] = {1, 1, 64}, depth65[3] = {1, 1, 65};
   assert(rd_subgroup_workgroup_valid(0, depth64, 256));
   assert(!rd_subgroup_workgroup_valid(0, depth65, 256));
   return 0;
}
