/* Host tests exercise the driver's extracted predicates, not copies. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

#include "local_read_eligibility_under_test.h"

int main(void)
{
   const VkFormat outputs[] = {
      VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
      VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB,
      VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R16G16B16A16_SFLOAT,
      VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_UNDEFINED,
   };
   for (unsigned flag = 0; flag < 2; flag++) {
      for (unsigned i = 0; i < sizeof(outputs) / sizeof(outputs[0]); i++) {
         assert(rd_local_read_format_pair_valid(VK_FORMAT_R16G16B16A16_SFLOAT,
                                                outputs[i], flag) ==
                (i == 0 || (flag && i == 1)));
         assert(!rd_local_read_format_pair_valid(VK_FORMAT_R8G8B8A8_UNORM,
                                                 outputs[i], flag));
         assert(!rd_local_read_format_pair_valid(VK_FORMAT_UNDEFINED, outputs[i], flag));
      }
      for (unsigned draws = 0; draws <= 65; draws++) {
         assert(rd_local_read_draw_count_valid(draws, 1, flag) ==
                (draws > 0 && draws <= (flag ? 64 : 16)));
         assert(!rd_local_read_draw_count_valid(draws, 0, flag));
         assert(!rd_local_read_draw_count_valid(draws, 2, flag));
      }
      assert(!rd_local_read_draw_count_valid(UINT32_MAX, 1, flag));
   }
   assert(rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 0));
   assert(rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                     VK_IMAGE_LAYOUT_GENERAL, 0, 0));
   assert(!rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_GENERAL, 1, 0));
   assert(!rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_GENERAL, 0, 1));
   assert(!rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0, 0));
   assert(!rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      VK_IMAGE_LAYOUT_GENERAL, 0, 0));
   assert(!rd_local_read_pattern_valid(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0));
   puts("LOCAL_READ_ELIGIBILITY PASS: opt-in RGBA8 output and bounded whole-stream replay");
   return 0;
}
