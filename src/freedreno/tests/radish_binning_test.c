/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#undef assert
#define assert(x) ((x) ? (void)0 : abort())
struct rd_vsc_pipe { uint32_t x, y, w, h; };
#include "binning_under_test.h"
int main(void)
{
   struct rd_vsc_pipe pipes[16] = {0};
   uint32_t counts[16];
   for (unsigned i = 0; i < 16; i++) counts[i] = UINT32_MAX;
   /* Inactive pipes need not write a count. */
   assert(rd_gmem_vsc_counts_valid(pipes, counts));
   for (unsigned i = 0; i < 16; i++) {
      pipes[i].w = pipes[i].h = 1;
      assert(!rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i] = 0;
      assert(rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i] = 0x20000 - 33;
      assert(rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i]++;
      assert(!rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i] = 0x20000;
      assert(!rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i] = UINT32_MAX;
      assert(!rd_gmem_vsc_counts_valid(pipes, counts));
      counts[i] = 0;
   }
   /* A late overflowing pipe must not be hidden by earlier valid pipes. */
   counts[15] = 0x20000 - 32;
   assert(!rd_gmem_vsc_counts_valid(pipes, counts));
   uint32_t overflow, missing;
   counts[0] = UINT32_MAX;
   rd_gmem_vsc_count_masks(0xffff, counts, &overflow, &missing);
   assert(overflow == (1u << 15) && missing == 1);
   rd_gmem_vsc_count_masks(0, counts, &overflow, &missing);
   assert(!overflow && !missing);
   counts[0] = 0x20000 - 33;
   rd_gmem_vsc_count_masks(1, counts, &overflow, &missing);
   assert(!overflow && !missing);
   counts[0]++;
   rd_gmem_vsc_count_masks(1, counts, &overflow, &missing);
   assert(overflow == 1 && !missing);
   return 0;
}
