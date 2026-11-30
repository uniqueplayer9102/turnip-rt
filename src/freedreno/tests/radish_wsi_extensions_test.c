#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

struct vk_device_extension_table {
   bool KHR_swapchain, KHR_incremental_present, GOOGLE_display_timing;
   bool KHR_swapchain_maintenance1, EXT_swapchain_maintenance1;
   bool KHR_present_id, KHR_present_wait;
};

#include "wsi_extensions_under_test.h"

int
main(void)
{
   for (unsigned graphics = 0; graphics < 2; graphics++) {
      for (unsigned timeline = 0; timeline < 2; timeline++) {
         struct vk_device_extension_table extensions = {
            .KHR_swapchain = true,
            .KHR_incremental_present = true,
            .GOOGLE_display_timing = true,
            .KHR_swapchain_maintenance1 = true,
            .EXT_swapchain_maintenance1 = true,
            /* Also verify that unsupported paths clear preexisting bits. */
            .KHR_present_id = true,
            .KHR_present_wait = true,
         };
         rd_device_extensions_for_wsi(&extensions, graphics, timeline);
         assert(extensions.KHR_swapchain == !!graphics);
         assert(extensions.KHR_incremental_present == !!graphics);
         assert(extensions.GOOGLE_display_timing == !!graphics);
         assert(extensions.KHR_swapchain_maintenance1 == !!graphics);
         assert(extensions.EXT_swapchain_maintenance1 == !!graphics);
         assert(extensions.KHR_present_id == !!(graphics && timeline));
         assert(extensions.KHR_present_wait == !!(graphics && timeline));
      }
   }
   puts("WSI_EXTENSIONS PASS: maintenance requires graphics; present ID/wait require graphics and runtime timeline support");
   return 0;
}
