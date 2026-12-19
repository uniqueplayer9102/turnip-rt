/*
 * Radish graphics helpers: pure, device-free functions shared between
 * rd_graphics.c (production) and the host unit tests. Keeping them here,
 * instead of buried in the 6k-line rd_graphics.c, lets the tests extract
 * exactly the code that ships (see radish_correctness_unit_test.py and
 * radish_polygon_mode_test.py, which read this file).
 *
 * Inclusion requirements (rd_graphics.c satisfies all of these):
 *   - "rd_private.h" first: provides struct rd_render, struct rd_draw,
 *     Vk* types and, transitively, UNREACHABLE from util/macros.h
 *   - "common/fd5_hw.h": A5XX_PC_RASTER_CNTL_* and PC_DRAW_* register bits
 * Host tests provide stub struct definitions and fd5_hw.h before
 * including the extracted copies.
 */
#ifndef RD_GRAPHICS_HELPERS_H
#define RD_GRAPHICS_HELPERS_H

#include <stdbool.h>
#include <string.h>

/* Classify only active VSC pipes. Poison is a missing write, not overflow. */
static void
rd_gmem_vsc_count_masks(uint32_t active, const uint32_t counts[16],
                        uint32_t *overflow, uint32_t *missing)
{
   *overflow = *missing = 0;
   for (unsigned i = 0; i < 16; i++) {
      if (!(active & (1u << i)))
         continue;
      if (counts[i] == UINT32_MAX)
         *missing |= 1u << i;
      else if (counts[i] >= 0x20000 - 32)
         *overflow |= 1u << i;
   }
}

static bool
rd_indirect_count_includes_draw(uint32_t draw_index, uint32_t draw_count)
{
   return draw_index < draw_count;
}

static bool
rd_attachment_ops_supported(VkAttachmentLoadOp load, VkAttachmentStoreOp store,
                            bool depth_stencil)
{
   if (load != VK_ATTACHMENT_LOAD_OP_LOAD && load != VK_ATTACHMENT_LOAD_OP_CLEAR &&
       load != VK_ATTACHMENT_LOAD_OP_DONT_CARE && load != VK_ATTACHMENT_LOAD_OP_NONE_KHR)
      return false;
   if (store != VK_ATTACHMENT_STORE_OP_STORE && store != VK_ATTACHMENT_STORE_OP_DONT_CARE &&
       store != VK_ATTACHMENT_STORE_OP_NONE_KHR)
      return false;
   /* The tiled depth/stencil path can copy an otherwise unaccessed aspect. */
   return !depth_stencil || (load != VK_ATTACHMENT_LOAD_OP_NONE_KHR &&
                             store != VK_ATTACHMENT_STORE_OP_NONE_KHR);
}

static bool
rd_render_color_none(const struct rd_render *render)
{
   if (render->sysmem_none)
      return true;
   for (unsigned i = 0; i < render->color_count; i++) {
      const struct rd_render_attachment *a = &render->color[i];
      if (a->view && (a->load_none || a->store_none ||
                      a->load == VK_ATTACHMENT_LOAD_OP_NONE_KHR ||
                      a->store == VK_ATTACHMENT_STORE_OP_NONE_KHR))
         return true;
   }
   return false;
}

static uint32_t
rd_polygon_raster_cntl(VkPolygonMode mode)
{
   enum adreno_pa_su_sc_draw type;
   switch (mode) {
   case VK_POLYGON_MODE_FILL: return 0;
   case VK_POLYGON_MODE_LINE: type = PC_DRAW_LINES; break;
   case VK_POLYGON_MODE_POINT: type = PC_DRAW_POINTS; break;
   default: UNREACHABLE("Invalid polygon mode");
   }
   return A5XX_PC_RASTER_CNTL_POLYMODE_ENABLE |
          A5XX_PC_RASTER_CNTL_POLYMODE_FRONT_PTYPE(type) |
          A5XX_PC_RASTER_CNTL_POLYMODE_BACK_PTYPE(type);
}

static bool
rd_gmem_draw_needs_idle(const struct rd_draw *previous, const struct rd_draw *draw)
{
   return previous->pipeline != draw->pipeline ||
      memcmp(&previous->ds, &draw->ds, sizeof(draw->ds)) ||
      memcmp(&previous->cb, &draw->cb, sizeof(draw->cb)) ||
      previous->cull != draw->cull || previous->front != draw->front ||
      previous->polygon_mode != draw->polygon_mode ||
      previous->bias_enable != draw->bias_enable ||
      previous->bias_constant != draw->bias_constant ||
      previous->bias_clamp != draw->bias_clamp || previous->bias_slope != draw->bias_slope ||
      previous->line_width != draw->line_width || previous->sample_mask != draw->sample_mask ||
      previous->alpha_to_coverage != draw->alpha_to_coverage;
}

#endif /* RD_GRAPHICS_HELPERS_H */
