#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "fd5_hw.h"
#define unreachable(message) abort()

struct rd_draw {
   void *pipeline;
   uint32_t ds, cb;
   VkCullModeFlags cull;
   VkFrontFace front;
   VkPolygonMode polygon_mode;
   bool bias_enable, alpha_to_coverage;
   float bias_constant, bias_clamp, bias_slope, line_width;
   uint16_t sample_mask;
};
#include "polygon_under_test.h"

int main(void)
{
   const VkPolygonMode modes[] = {
      VK_POLYGON_MODE_FILL, VK_POLYGON_MODE_LINE, VK_POLYGON_MODE_POINT,
   };
   /* Register bits from a5xx.xml, independent of the production builders. */
   const uint32_t packets[] = {0, 0x49, 0x40};
   for (unsigned i = 0; i < 3; i++) {
      assert(rd_polygon_raster_cntl(modes[i]) == packets[i]);
      for (unsigned j = 0; j < 3; j++) {
         struct rd_draw previous = {.polygon_mode = modes[i], .line_width = 1};
         struct rd_draw draw = previous;
         draw.polygon_mode = modes[j];
         assert(rd_gmem_draw_needs_idle(&previous, &draw) == (i != j));
         for (unsigned cull = 0; cull < 4; cull++) {
            draw = previous;
            draw.cull = cull;
            assert(rd_gmem_draw_needs_idle(&previous, &draw) == (cull != 0));
         }
      }
   }
   puts("RADISH_POLYGON_MODE_HOST PASS: fill/line/point packets and replay transitions");
   return 0;
}
