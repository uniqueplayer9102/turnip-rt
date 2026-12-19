#include "rd_graphics_internal.h"
#include "rd_graphics_helpers.h"

/* --- color-only GMEM (tiled) render path --------------------------------- */

/* A5xx can render color-only passes into on-chip GMEM tile by tile instead
 * of streaming every pixel through the system-memory bus twice per frame.
 * The flow follows freedreno's a5xx gmem path (fd5_gmem.c/fd5_emit.c, MIT):
 * per tile, optionally restore the previous contents into GMEM, replay the
 * draw stream under the tile scissor, then store the tile back out. Draw
 * visibility is forced by default; optional HW binning supplies an overflow-
 * checked visibility stream with the same draws in the same order. The memory
 * traffic still drops from two full-surface sysmem passes to GMEM plus one
 * final store per tile. This is the default for eligible passes; set
 * RADISH_GMEM=0 or drop a gmem_disabled marker file to fall back to bypass. */

struct rd_gmem_layout {
   uint32_t bin_w, bin_h, cpp, cbuf_base;
};

static unsigned
rd_gmem_div_align(unsigned num, unsigned denom, unsigned al)
{
   return align(1 + (num - 1) / denom, al);
}

static bool
rd_gmem_layout_fits(struct rd_gmem_layout *l, uint32_t gmem_size)
{
   uint64_t total = (uint64_t)l->cbuf_base +
                    (uint64_t)l->bin_w * l->bin_h * l->cpp;
   return total <= gmem_size;
}

static bool
rd_gmem_layout_init(struct rd_gmem_layout *l, uint32_t cpp, uint32_t width,
                    uint32_t height, const struct fd_dev_info *info,
                    uint32_t gmem_size)
{
   if (!cpp || !width || !height || !gmem_size || !info->tile_align_w ||
       !info->tile_align_h || !info->tile_max_w || !info->tile_max_h)
      return false;
   l->cpp = cpp;
   l->cbuf_base = 0;
   int64_t requested_w = debug_get_option_gmem_fp16_bin_w();
   int64_t requested_h = debug_get_option_gmem_fp16_bin_h();
   if (cpp == 8 && requested_w > 0 && requested_h > 0 &&
       requested_w <= info->tile_max_w && requested_h <= info->tile_max_h &&
       !(requested_w % info->tile_align_w) && !(requested_h % info->tile_align_h)) {
      struct rd_gmem_layout candidate = { .bin_w = requested_w, .bin_h = requested_h, .cpp = cpp };
      if (rd_gmem_layout_fits(&candidate, gmem_size)) {
         *l = candidate;
         return true;
      }
   }
   uint32_t max_w = info->tile_max_w - info->tile_max_w % info->tile_align_w;
   uint32_t max_h = info->tile_max_h - info->tile_max_h % info->tile_align_h;
   if (!max_w || !max_h)
      return false;
   unsigned nbins_x = 1 + (width - 1) / max_w, nbins_y = 1 + (height - 1) / max_h;
   l->bin_w = rd_gmem_div_align(width, nbins_x, info->tile_align_w);
   l->bin_h = rd_gmem_div_align(height, nbins_y, info->tile_align_h);
   while (!rd_gmem_layout_fits(l, gmem_size)) {
      if (nbins_x >= 32 && nbins_y >= 32)
         return false;
      if ((l->bin_w <= l->bin_h && nbins_x < 32) || nbins_y >= 32)
         l->bin_w = rd_gmem_div_align(width, ++nbins_x, info->tile_align_w);
      else
         l->bin_h = rd_gmem_div_align(height, ++nbins_y, info->tile_align_h);
   }
   return true;
}

/* Runtime gate for the GMEM path. GMEM is the default for eligible passes;
 * RADISH_GMEM=0 forces the sysmem (bypass) path. A marker file is also
 * honored so a long-lived compositor can fall back to bypass without being
 * restarted. */
static bool
rd_gmem_enabled(const struct rd_device *device)
{
   if (!debug_get_option_gmem())
      return false;
   if (device->gmem_disable_file && access(device->gmem_disable_file, F_OK) == 0)
      return false;
   return true;
}

static bool
rd_gmem_conversion_supported(const struct rd_render *render)
{
   if (!debug_get_option_gmem_conversion_pass() || render->color_count != 1 ||
       !render->color[0].view || render->color[0].view->vk.format != VK_FORMAT_B8G8R8A8_UNORM ||
       util_dynarray_num_elements(&render->draws, struct rd_draw) != 1)
      return false;
   const struct rd_draw *draw = util_dynarray_begin(&render->draws);
   if (render->color[0].load != VK_ATTACHMENT_LOAD_OP_LOAD &&
       (draw->scissor.offset.x > render->area.offset.x ||
        draw->scissor.offset.y > render->area.offset.y ||
        (int64_t)draw->scissor.offset.x + draw->scissor.extent.width <
           (int64_t)render->area.offset.x + render->area.extent.width ||
        (int64_t)draw->scissor.offset.y + draw->scissor.extent.height <
           (int64_t)render->area.offset.y + render->area.extent.height))
      return false;
   const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
   const struct rd_pipeline *stage = gfx->fs.res;
   if (gfx->vs.res->resource_count || !gfx->fs.v->has_no_side_effects || !draw->descriptors[1])
      return false;
   const struct rd_image *target = container_of(render->color[0].view->vk.image, struct rd_image, vk);
   if (!target->memory || !target->memory->bo->handle)
      return false;
   const struct rd_image_view *view = NULL;
   for (unsigned i = 0; i < stage->resource_count; i++) {
      if (!(stage->resource_usage.descriptors & (UINT64_C(1) << i)))
         continue;
      VkDescriptorType type = stage->resources[i].type;
      if (type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
         if (view)
            return false;
         view = draw->descriptors[1][i].image_view;
         if (!view)
            return false;
      } else if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                 type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
         const struct rd_image_view *sampled = draw->descriptors[1][i].image_view;
         if (!sampled)
            return false;
         const struct rd_image *image = container_of(sampled->vk.image, struct rd_image, vk);
         if (!image->memory || !image->memory->bo->handle ||
             image->memory->bo->handle == target->memory->bo->handle)
            return false;
      } else if (type != VK_DESCRIPTOR_TYPE_SAMPLER) {
         return false;
      }
   }
   if (!view || view->vk.format != VK_FORMAT_R16G16B16A16_SFLOAT ||
       view->vk.view_type != VK_IMAGE_VIEW_TYPE_2D || view->vk.level_count != 1 ||
       view->vk.layer_count != 1 || view->vk.base_mip_level || view->vk.base_array_layer ||
       view->vk.aspects != VK_IMAGE_ASPECT_COLOR_BIT)
      return false;
   const struct rd_image *source = container_of(view->vk.image, struct rd_image, vk);
   if (!source->memory || !target->memory || source->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       !source->memory->bo->handle || !target->memory->bo->handle ||
       source->memory->bo->handle == target->memory->bo->handle ||
       view->vk.extent.width != render->color[0].view->vk.extent.width ||
       view->vk.extent.height != render->color[0].view->vk.extent.height)
      return false;
   return true;
}

bool
rd_execute_render_gmem_supported(struct rd_device *device,
                                 const struct rd_render *render)
{
   /* Bypass emits no load/store operations. Keep NONE there, including
    * timestamp segments: GMEM boundary preservation can restore whole tiles. */
   if (rd_render_color_none(render))
      return false;
   if (!rd_gmem_enabled(device))
      return false;
   if (render->depth.view || render->stencil.view)
      return false;
   if (render->samples != VK_SAMPLE_COUNT_1_BIT)
      return false;
   if (render->color_count != 1 || !render->color[0].view)
      return false;
   if (render->layers != 1 || render->view_mask)
      return false;
   if (!device->gmem_size_valid || !device->gmem_size)
      return false;
   if (render->queries.size)
      return false;
   if (!util_dynarray_num_elements(&render->draws, struct rd_draw))
      return false;
   bool conversion = rd_gmem_conversion_supported(render);
   if (util_dynarray_num_elements(&render->draws, struct rd_draw) <
        (unsigned)debug_get_option_gmem_min_draws() && !conversion)
      return false;
   if (!list_is_empty(&device->active_queries))
      return false;
   util_dynarray_foreach(&render->draws, struct rd_draw, d) {
      if (d->barrier || d->occlusion_pool ||
          (rd_draw_uses_input_attachment(d) && !conversion))
         return false;
      if (d->indexed && (!d->index_buffer || !d->index_buffer->memory ||
                         !d->index_buffer->memory->bo))
         return false;
      /* Indirect draws are CPU-resolved in rd_execute_render_gmem, the same
       * as the sysmem path. Reject invalid argument buffers here so they
       * still fall back to sysmem and fail there, not mid-tile. */
      if (d->indirect) {
         VkDeviceSize command_size = d->indexed ? sizeof(VkDrawIndexedIndirectCommand) :
                                                  sizeof(VkDrawIndirectCommand);
         if (!d->indirect->memory || !d->indirect->memory->bo ||
             d->indirect_offset > d->indirect->vk.size ||
             command_size > d->indirect->vk.size - d->indirect_offset)
            return false;
      }
      const struct rd_image *image =
         container_of(render->color[0].view->vk.image, struct rd_image, vk);
      if (!image->memory || image->vk.samples != VK_SAMPLE_COUNT_1_BIT)
         return false;
   }
   return true;
}

/* This path only ever takes a single colour attachment, so slots 1..7 stay
 * disabled for the whole render. Emitting them once before the tile loop
 * instead of per tile keeps ~90 dwords per tile out of the ring. */
static void
rd_gmem_emit_mrt_disabled(struct fd_ringbuffer *ring)
{
   for (unsigned i = 1; i < A5XX_MAX_RENDER_TARGETS; i++) {
      OUT_PKT4(ring, REG_A5XX_RB_MRT_BUF_INFO(i), 5);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_PKT4(ring, REG_A5XX_SP_FS_MRT_REG(i), 1);
      OUT_RING(ring, 0);
      OUT_PKT4(ring, REG_A5XX_RB_MRT_FLAG_BUFFER(i), 4);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
   }
}

/* Configures the active target. Slots 1..7 are left alone; they were
 * disabled once by rd_gmem_emit_mrt_disabled before the tile loop. */
static void
rd_gmem_emit_mrt(struct fd_ringbuffer *ring, struct rd_device *device,
                 const struct rd_render *render,
                 const struct rd_gmem_layout *l, bool gmem)
{
   const struct vk_image_view *view = &render->color[0].view->vk;
   const struct rd_image *image = container_of(view->image, struct rd_image, vk);
   enum pipe_format pformat = vk_format_to_pipe_format(view->format);
   enum a5xx_color_fmt format = rd5_pipe2color(pformat);
   enum a3xx_color_swap swap = rd5_pipe2swap(pformat);
   bool srgb = util_format_is_srgb(pformat);
   bool sint = util_format_is_pure_sint(pformat);
   bool uint = util_format_is_pure_uint(pformat);
   enum a5xx_tile_mode tile_mode;
   uint32_t stride, size;
   VkDeviceSize offset = 0;
   if (gmem) {
      tile_mode = TILE5_2;
      stride = l->bin_w * l->cpp;
      size = stride * l->bin_h;
   } else {
      const struct rd_image_level *level = &image->levels[view->base_mip_level];
      tile_mode = image->native_layout.tile_mode;
      stride = level->row_pitch;
      size = level->array_pitch;
      offset = image->memory_offset + level->offset +
               (VkDeviceSize)view->base_array_layer *
                      (image->vk.image_type == VK_IMAGE_TYPE_3D ?
                          level->depth_pitch : level->array_pitch);
   }
   OUT_PKT4(ring, REG_A5XX_RB_MRT_BUF_INFO(0), 5);
   OUT_RING(ring, A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(format) |
                     A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(tile_mode) |
                     A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(swap) |
                     COND(gmem, 0x800) |
                     COND(srgb, A5XX_RB_MRT_BUF_INFO_COLOR_SRGB));
   OUT_RING(ring, A5XX_RB_MRT_PITCH(stride));
   OUT_RING(ring, A5XX_RB_MRT_ARRAY_PITCH(size));
   if (gmem) {
      /* fd5 emits the raw GMEM offset here (cbuf_base, usually 0) — the
       * RB resolves it on-chip, no kernel IOVA is added */
      OUT_RING(ring, l->cbuf_base);
      OUT_RING(ring, 0);
   } else {
      OUT_RELOC(ring, image->memory->bo, offset, 0, 0);
   }
   OUT_PKT4(ring, REG_A5XX_SP_FS_MRT_REG(0), 1);
   OUT_RING(ring, A5XX_SP_FS_MRT_REG_COLOR_FORMAT(format) |
                     COND(sint, A5XX_SP_FS_MRT_REG_COLOR_SINT) |
                     COND(uint, A5XX_SP_FS_MRT_REG_COLOR_UINT) |
                     COND(srgb, A5XX_SP_FS_MRT_REG_COLOR_SRGB));
   OUT_PKT4(ring, REG_A5XX_RB_MRT_FLAG_BUFFER(0), 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, 0);
}

static void
rd_gmem_blit(struct fd_ringbuffer *ring, struct rd_device *device,
             const struct rd_render *render,
             const struct rd_gmem_layout *l, bool store)
{
   const struct vk_image_view *view = &render->color[0].view->vk;
   const struct rd_image *image = container_of(view->image, struct rd_image, vk);
   const struct rd_image_level *level = &image->levels[view->base_mip_level];

   OUT_PKT4(ring, REG_A5XX_RB_BLIT_FLAG_DST, 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, 0);

   OUT_PKT4(ring, REG_A5XX_RB_RESOLVE_CNTL_3, 5);
   /* 0x0 mem->gmem (restore), 0x4 gmem->mem without flag buffer (store) */
   OUT_RING(ring, store ? 0x00000004 |
            COND(image->native_layout.tile_mode, A5XX_RB_RESOLVE_CNTL_3_TILED) : 0x00000000);
   if (store) {
      OUT_RELOC(ring, image->memory->bo,
                image->memory_offset + level->offset +
                (VkDeviceSize)view->base_array_layer *
                   (image->vk.image_type == VK_IMAGE_TYPE_3D ?
                       level->depth_pitch : level->array_pitch), 0, 0);
      OUT_RING(ring, A5XX_RB_BLIT_DST_PITCH(level->row_pitch));
      OUT_RING(ring, A5XX_RB_BLIT_DST_ARRAY_PITCH(level->array_pitch));
   } else {
      OUT_RING(ring, l->cbuf_base);
      OUT_RING(ring, 0);
      OUT_RING(ring, A5XX_RB_BLIT_DST_PITCH(l->bin_w * l->cpp));
      OUT_RING(ring, A5XX_RB_BLIT_DST_ARRAY_PITCH(l->bin_w * l->bin_h * l->cpp));
   }
   OUT_PKT4(ring, REG_A5XX_RB_BLIT_CNTL, 1);
   OUT_RING(ring, A5XX_RB_BLIT_CNTL_BUF(BLIT_MRT0));

   rd_event(ring, device, CCU_RESOLVE, true);
}

/* Reference a recorded draw stream from the tile's command ring. One
 * CP_INDIRECT_BUFFER per ring chunk, matching how freedreno's a5xx path
 * re-uses batch->draw across tiles. */
static void
rd_gmem_emit_draw_ib(struct fd_ringbuffer *ring, struct fd_ringbuffer *draw_ring)
{
   for (uint32_t i = 0; i < fd_ringbuffer_cmd_count(draw_ring); i++) {
      uint64_t iova;
      uint32_t size = fd_ringbuffer_attach_ring(ring, draw_ring, i, &iova);
      if (!size)
         continue;
      OUT_PKT7(ring, CP_INDIRECT_BUFFER, 3);
      OUT_RING(ring, iova & 0xffffffff);
      OUT_RING(ring, iova >> 32);
      OUT_RING(ring, size / sizeof(uint32_t));
   }
}

struct rd_gmem_draw_seg {
   uint32_t first_chunk, last_chunk;
   uint32_t first_offset, last_offset;
   const struct rd_draw *draw;
   struct rd_draw resolved_draw;
   int64_t minx, miny, maxx, maxy;
   bool cullable;
};

static void
rd_gmem_draw_bounds(const struct rd_render *render, const struct rd_draw *draw,
                    struct rd_gmem_draw_seg *seg)
{
   seg->minx = MAX2(draw->scissor.offset.x, render->area.offset.x);
   seg->miny = MAX2(draw->scissor.offset.y, render->area.offset.y);
   seg->maxx = MIN2((int64_t)draw->scissor.offset.x + draw->scissor.extent.width,
                   (int64_t)render->area.offset.x + render->area.extent.width);
   seg->maxy = MIN2((int64_t)draw->scissor.offset.y + draw->scissor.extent.height,
                   (int64_t)render->area.offset.y + render->area.extent.height);
   const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
   seg->cullable = !gfx->vs.res->resource_count && gfx->fs.v->has_no_side_effects;
}

static unsigned
rd_gmem_emit_draw_seg(struct fd_ringbuffer *ring, struct fd_ringbuffer *draw_ring,
                      const struct rd_gmem_draw_seg *seg)
{
   unsigned ibs = 0;
   for (uint32_t chunk = seg->first_chunk; chunk <= seg->last_chunk; chunk++) {
      uint64_t iova;
      uint32_t size = fd_ringbuffer_attach_ring(ring, draw_ring, chunk, &iova);
      uint32_t first = chunk == seg->first_chunk ? seg->first_offset : 0;
      uint32_t last = chunk == seg->last_chunk ? seg->last_offset : size / 4;
      assert(first <= last && last <= size / 4);
      if (first == last)
         continue;
      iova += (uint64_t)first * sizeof(uint32_t);
      OUT_PKT7(ring, CP_INDIRECT_BUFFER, 3);
      OUT_RING(ring, iova & 0xffffffff);
      OUT_RING(ring, iova >> 32);
      OUT_RING(ring, last - first);
      ibs++;
   }
   return ibs;
}

static bool
rd_gmem_tile_has_draws(const struct rd_gmem_draw_seg *segs, size_t count,
                       uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
   int64_t maxx = (int64_t)x + width;
   int64_t maxy = (int64_t)y + height;
   for (size_t i = 0; i < count; i++) {
      const struct rd_gmem_draw_seg *seg = &segs[i];
      if (seg->maxx > seg->minx && seg->maxy > seg->miny &&
          seg->maxx > x && seg->minx < maxx &&
          seg->maxy > y && seg->miny < maxy)
         return true;
   }
   return false;
}

static void
rd_gmem_emit_msaa_once(struct fd_ringbuffer *ring)
{
   OUT_PKT4(ring, REG_A5XX_TPL1_TP_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_TPL1_TP_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   OUT_RING(ring, A5XX_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                  A5XX_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE);
   OUT_PKT4(ring, REG_A5XX_RB_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_RB_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   OUT_RING(ring, A5XX_RB_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                  A5XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE);
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_GRAS_SC_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   OUT_RING(ring, A5XX_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                   A5XX_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE);
}

static bool
rd_gmem_fp16_view(const struct rd_render *render, VkFormat format)
{
   if (render->layers != 1 || render->view_mask || render->depth.view ||
       render->stencil.view || render->color_count != 1 || render->color[0].resolve ||
       render->trailing_barrier ||
       render->samples != VK_SAMPLE_COUNT_1_BIT || !render->color[0].view)
      return false;
   const struct vk_image_view *view = &render->color[0].view->vk;
   const struct rd_image *image = container_of(view->image, struct rd_image, vk);
   return view->format == format && image->vk.format == format &&
      image->vk.samples == VK_SAMPLE_COUNT_1_BIT && image->vk.image_type == VK_IMAGE_TYPE_2D &&
      image->vk.mip_levels == 1 && image->vk.array_layers == 1 &&
      view->view_type == VK_IMAGE_VIEW_TYPE_2D && view->aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
      view->level_count == 1 && view->layer_count == 1 &&
      !view->base_mip_level && !view->base_array_layer &&
      image->memory && image->memory->bo && image->memory->bo->handle &&
      image->native_layout.tile_mode == TILE5_LINEAR;
}

static bool
rd_gmem_fp16_draw(const struct rd_draw *draw, const struct rd_image *src,
                 const struct rd_image *dst, uint32_t *input_slot)
{
   const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
   const struct rd_pipeline *fs = gfx->fs.res;
   if (debug_get_option_local_read_prototype() && fs->local_read_input_invalid)
      return false;
   if (draw->barrier || draw->indexed || draw->indirect ||
       (gfx->state.vi && gfx->state.vi->attributes_valid) ||
       gfx->vs.res->resource_count || fs->buffer_count || fs->resource_usage.image_count ||
       fs->sampling_mask || !gfx->fs.v->has_no_side_effects)
      return false;

   /* The producer cannot read either render target. The consumer may only
    * read the producer through the one pixel-local input attachment. */
   uint32_t input = UINT32_MAX;
   for (unsigned i = 0; i < fs->resource_count; i++) {
      if (!(fs->resource_usage.descriptors & (UINT64_C(1) << i)))
         continue;
      if (!draw->descriptors[1])
         return false;
      const struct rd_descriptor *desc = &draw->descriptors[1][i];
      if (fs->resources[i].type == VK_DESCRIPTOR_TYPE_SAMPLER)
         continue;
      if (!desc->image_view)
         return false;
      const struct vk_image_view *view = &desc->image_view->vk;
      if (fs->resources[i].type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
         if (debug_get_option_local_read_prototype() &&
             desc->image_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
             desc->image_layout != VK_IMAGE_LAYOUT_GENERAL)
            return false;
         if (!input_slot || input != UINT32_MAX || view->image != &src->vk ||
             view->format != VK_FORMAT_R16G16B16A16_SFLOAT ||
             view->aspects != VK_IMAGE_ASPECT_COLOR_BIT || view->view_type != VK_IMAGE_VIEW_TYPE_2D ||
             view->level_count != 1 || view->layer_count != 1 ||
             view->base_mip_level || view->base_array_layer ||
             view->swizzle.r != VK_COMPONENT_SWIZZLE_R || view->swizzle.g != VK_COMPONENT_SWIZZLE_G ||
             view->swizzle.b != VK_COMPONENT_SWIZZLE_B || view->swizzle.a != VK_COMPONENT_SWIZZLE_A)
            return false;
         input = i;
      } else if (fs->resources[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                 fs->resources[i].type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
         const struct rd_image *image = container_of(view->image, struct rd_image, vk);
         if (!image->memory || !image->memory->bo || !image->memory->bo->handle ||
             image->memory->bo->handle == src->memory->bo->handle ||
             image->memory->bo->handle == dst->memory->bo->handle)
            return false;
      } else {
         return false;
      }
   }

   if (!input_slot)
      return true;
   if (input == UINT32_MAX || gfx->fs.v->constlen * 4 < RD_GFX_VIEW_DWORD + 4)
      return false;
   *input_slot = UINT32_MAX;
   for (unsigned slot = 0; slot < fs->resource_usage.texture_count; slot++) {
      if (!(fs->resource_usage.textures & (1u << slot)) || fs->texture_descriptors[slot] != input)
         continue;
      if (*input_slot != UINT32_MAX || fs->texture_planes[slot])
         return false;
      *input_slot = slot;
   }
   return *input_slot != UINT32_MAX;
}

struct rd_vsc_pipe {
   uint32_t x, y, w, h;
};

static void
rd_gmem_emit_tile(struct fd_ringbuffer *ring, struct rd_device *device,
                  uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  bool binning, uint32_t pipe, uint32_t slot,
                  const struct rd_vsc_pipe *pipes)
{
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_WINDOW_SCISSOR_TL, 2);
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_TL_X(x) | A5XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(y));
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_BR_X(x + w - 1) |
                   A5XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(y + h - 1));
   OUT_PKT4(ring, REG_A5XX_RB_RESOLVE_CNTL_1, 2);
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_1_X(x) | A5XX_RB_RESOLVE_CNTL_1_Y(y));
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_2_X(x + w - 1) | A5XX_RB_RESOLVE_CNTL_2_Y(y + h - 1));
   if (binning) {
      OUT_PKT7(ring, CP_WAIT_FOR_ME, 0);
      /* Consumer draws consult the completed, overflow-checked VSC stream. */
      OUT_PKT7(ring, CP_SET_VISIBILITY_OVERRIDE, 1);
      OUT_RING(ring, 0);
      OUT_PKT7(ring, CP_SET_BIN_DATA5, 5);
      OUT_RING(ring, CP_SET_BIN_DATA5_0_VSC_SIZE(pipes[pipe].w * pipes[pipe].h) |
                     CP_SET_BIN_DATA5_0_VSC_N(slot));
      OUT_RELOC(ring, device->vsc_pipe_bo[pipe], 0, 0, 0);
      OUT_RELOC(ring, device->vsc_size_bo, pipe * 4, 0, 0);
   } else {
      OUT_PKT7(ring, CP_SET_VISIBILITY_OVERRIDE, 1);
      OUT_RING(ring, 0x1);
   }
   OUT_PKT4(ring, REG_A5XX_RB_WINDOW_OFFSET, 1);
   OUT_RING(ring, A5XX_RB_WINDOW_OFFSET_X(x) | A5XX_RB_WINDOW_OFFSET_Y(y));
}

static bool
rd_gmem_vsc_layout(struct rd_vsc_pipe pipes[16], uint32_t nbins_x, uint32_t nbins_y,
                   uint32_t *tpp_x_out, uint32_t *tpp_y_out, uint32_t *pipe_cols_out)
{
   uint32_t tpp_x = 1, tpp_y = 1;
   while (DIV_ROUND_UP(nbins_x, tpp_x) * DIV_ROUND_UP(nbins_y, tpp_y) > 16) {
      uint32_t cols = DIV_ROUND_UP(nbins_x, tpp_x);
      uint32_t rows = DIV_ROUND_UP(nbins_y, tpp_y);
      if (cols >= rows)
         tpp_x++;
      else
         tpp_y++;
   }
   uint32_t cols = DIV_ROUND_UP(nbins_x, tpp_x);
   uint32_t rows = DIV_ROUND_UP(nbins_y, tpp_y);
   if (tpp_x * tpp_y > 32 || tpp_x > 15 || tpp_y > 15)
      return false;
   memset(pipes, 0, sizeof(*pipes) * 16);
   for (uint32_t py = 0; py < rows; py++) {
      for (uint32_t px = 0; px < cols; px++) {
         uint32_t pipe = py * cols + px;
         pipes[pipe] = (struct rd_vsc_pipe) {
            .x = px * tpp_x, .y = py * tpp_y,
            .w = MIN2(tpp_x, nbins_x - px * tpp_x),
            .h = MIN2(tpp_y, nbins_y - py * tpp_y),
         };
      }
   }
   *tpp_x_out = tpp_x;
   *tpp_y_out = tpp_y;
   *pipe_cols_out = cols;
   return true;
}

static void
rd_gmem_emit_binning_pass(struct fd_ringbuffer *ring, struct rd_device *device,
                          struct fd_ringbuffer *bin_ring, uint32_t width, uint32_t height,
                          uint32_t bin_w, uint32_t bin_h, const struct rd_vsc_pipe pipes[16])
{
   OUT_WFI5(ring);
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BINNING));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, CP_SET_RENDER_MODE_3_VSC_ENABLE);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
   OUT_RING(ring, A5XX_RB_CNTL_WIDTH(bin_w) | A5XX_RB_CNTL_HEIGHT(bin_h));
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_CNTL, 1);
   OUT_RING(ring, A5XX_RB_RENDER_CNTL_BINNING_PASS |
                  A5XX_RB_RENDER_CNTL_DISABLE_COLOR_PIPE);
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_CNTL, 1);
   OUT_RING(ring, A5XX_GRAS_SC_CNTL_BINNING_PASS);
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_WINDOW_SCISSOR_TL, 2);
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_TL_X(0) | A5XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(0));
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_BR_X(width - 1) |
                  A5XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(height - 1));
   OUT_PKT4(ring, REG_A5XX_RB_RESOLVE_CNTL_1, 2);
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_1_X(0) | A5XX_RB_RESOLVE_CNTL_1_Y(0));
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_2_X(width - 1) | A5XX_RB_RESOLVE_CNTL_2_Y(height - 1));
   OUT_PKT4(ring, REG_A5XX_VSC_BIN_SIZE, 3);
   OUT_RING(ring, A5XX_VSC_BIN_SIZE_WIDTH(bin_w) | A5XX_VSC_BIN_SIZE_HEIGHT(bin_h));
   OUT_RELOC(ring, device->vsc_size_bo, 0, 0, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_0BC5, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VSC_PIPE_CONFIG_REG(0), 16);
   for (uint32_t i = 0; i < 16; i++)
      OUT_RING(ring, A5XX_VSC_PIPE_CONFIG_REG_X(pipes[i].x) |
                     A5XX_VSC_PIPE_CONFIG_REG_Y(pipes[i].y) |
                     A5XX_VSC_PIPE_CONFIG_REG_W(pipes[i].w) |
                     A5XX_VSC_PIPE_CONFIG_REG_H(pipes[i].h));
   OUT_PKT4(ring, REG_A5XX_VSC_PIPE_DATA_ADDRESS_LO(0), 32);
   for (uint32_t i = 0; i < 16; i++)
      OUT_RELOC(ring, device->vsc_pipe_bo[i], 0, 0, 0);
   OUT_PKT4(ring, REG_A5XX_VSC_PIPE_DATA_LENGTH_REG(0), 16);
   for (uint32_t i = 0; i < 16; i++)
      OUT_RING(ring, 0x20000 - 32);
   OUT_PKT4(ring, REG_A5XX_VPC_MODE_CNTL, 1);
   OUT_RING(ring, A5XX_VPC_MODE_CNTL_BINNING_PASS);
   rd_event(ring, device, VSC_BINNING_START, false);
   OUT_PKT4(ring, REG_A5XX_RB_WINDOW_OFFSET, 1);
   OUT_RING(ring, A5XX_RB_WINDOW_OFFSET_X(0) | A5XX_RB_WINDOW_OFFSET_Y(0));
   rd_gmem_emit_draw_ib(ring, bin_ring);
   OUT_PKT7(ring, CP_WAIT_FOR_ME, 0);
   rd_event(ring, device, VSC_BINNING_END, false);
   rd_event(ring, device, CACHE_FLUSH_TS, true);
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_VPC_MODE_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(GMEM));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, CP_SET_RENDER_MODE_3_GMEM_ENABLE);
   OUT_RING(ring, 0x1);
}

static bool
rd_gmem_vsc_counts_valid(const struct rd_vsc_pipe pipes[16], const uint32_t counts[16])
{
   for (unsigned i = 0; i < 16; i++) {
      /* Equality is unsafe too: reserve the hardware's 32-byte tail.
       * UINT32_MAX poison catches missing count writes. */
      if (pipes[i].w && pipes[i].h && counts[i] >= 0x20000 - 32)
         return false;
   }
   return true;
}

/* Debug-only metadata from the existing probe; no extra GPU work/readback. */
struct rd_hw_binning_diag {
   const char *reason;
   bool probe, counts_valid;
   uint32_t active, overflow, missing, counts[16];
};

static void
rd_gmem_hw_binning_report(const struct rd_hw_binning_diag *diag, bool selected)
{
   if (!debug_get_option_gmem_hw_binning_debug())
      return;
   fprintf(stderr, "RADISH_GMEM_HW_BINNING version=1 requested=%u selected=%u reason=%s"
           " probe=%u counts_valid=%u active=%u overflow=%u missing=%u counts=",
           debug_get_option_gmem_hw_binning(), selected, diag->reason,
           diag->probe, diag->counts_valid, diag->active, diag->overflow, diag->missing);
   if (!diag->counts_valid) {
      fprintf(stderr, "none");
   } else {
      for (unsigned i = 0; i < 16; i++)
         fprintf(stderr, "%s%u", i ? "," : "", diag->counts[i]);
   }
   fprintf(stderr, "\n");
}

/* The experimental path deliberately pays a CPU completion here: never
 * consume truncated visibility, and never use counts left by an earlier pass.
 * Record binning on its own submit so every resource BO belongs to that submit. */
static VkResult
rd_gmem_run_binning(struct rd_device *device, const struct rd_render *render,
                    const struct rd_gmem_draw_seg *segs, size_t nr_segs,
                    uint32_t width, uint32_t height,
                    uint32_t bin_w, uint32_t bin_h, const struct rd_vsc_pipe pipes[16],
                    bool *hw_binning, struct rd_hw_binning_diag *diag)
{
   *hw_binning = false;
   diag->reason = "drain_failed";
   VkResult result = rd_queue_drain_pending(device);
   if (result != VK_SUCCESS)
      return result;
   diag->reason = "write_prep_failed";
   if (fd_bo_cpu_prep(device->vsc_size_bo, device->pipe, FD_BO_PREP_WRITE))
      return VK_SUCCESS;
   diag->reason = "map_failed";
   uint32_t *counts = fd_bo_map(device->vsc_size_bo);
   if (!counts)
      return VK_SUCCESS;
   for (unsigned i = 0; i < 16; i++)
      counts[i] = UINT32_MAX;
   __sync_synchronize();

   diag->reason = "probe_alloc_failed";
   struct fd_submit *probe = fd_submit_new(device->pipe);
   if (!probe)
      return VK_SUCCESS;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(probe, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(probe);
      return VK_SUCCESS;
   }
   struct fd_ringbuffer *bin_ring = fd_submit_new_ringbuffer(probe, 0,
      FD_RINGBUFFER_GROWABLE);
   if (!bin_ring) {
      fd_ringbuffer_del(ring);
      fd_submit_del(probe);
      return VK_SUCCESS;
   }
   diag->reason = "bin_draw_failed";
   struct rd_gfx_program_cache cache = {0};
   for (size_t i = 0; i < nr_segs; i++) {
      /* Empty draws emit nothing in either pass; omitting them from both
       * keeps the binning and consumer draw streams 1:1. */
      if (segs[i].maxx <= segs[i].minx || segs[i].maxy <= segs[i].miny)
         continue;
      if (!rd_gfx_draw(bin_ring, device, render, segs[i].draw, &cache,
                       true, UINT32_MAX, true)) {
         fd_ringbuffer_del(bin_ring);
         fd_ringbuffer_del(ring);
         fd_submit_del(probe);
         return VK_SUCCESS;
      }
   }
   rd_gfx_restore(ring, device);
   rd_gmem_emit_binning_pass(ring, device, bin_ring, width, height,
                             bin_w, bin_h, pipes);
   fd_ringbuffer_del(bin_ring);
   rd_flush(device, ring);
   diag->probe = true;
   diag->reason = "probe_submit_failed";
   result = rd_finish_submit(device, probe, ring, NULL, NULL);
   if (result != VK_SUCCESS)
      return result;
   diag->reason = "read_prep_failed";
   if (fd_bo_cpu_prep(device->vsc_size_bo, device->pipe, FD_BO_PREP_READ))
      return VK_SUCCESS;
   __sync_synchronize();
   *hw_binning = rd_gmem_vsc_counts_valid(pipes, counts);
   diag->reason = *hw_binning ? "selected" : "invalid_counts";
   if (debug_get_option_gmem_hw_binning_debug()) {
      diag->counts_valid = true;
      memcpy(diag->counts, counts, sizeof(diag->counts));
      for (unsigned i = 0; i < 16; i++)
         if (pipes[i].w && pipes[i].h)
            diag->active |= 1u << i;
      rd_gmem_vsc_count_masks(diag->active, diag->counts, &diag->overflow, &diag->missing);
      if (diag->missing)
         diag->reason = diag->overflow ? "overflow_missing_write" : "missing_write";
      else if (diag->overflow)
         diag->reason = "overflow";
   }
   return VK_SUCCESS;
}

static void
rd_gmem_bind_tile_target(struct fd_ringbuffer *ring, struct rd_device *device,
                         const struct rd_render *render, const struct rd_gmem_layout *layout, bool load)
{
   uint32_t bin = A5XX_RB_CNTL_WIDTH(layout->bin_w) | A5XX_RB_CNTL_HEIGHT(layout->bin_h);
   if (load) {
      OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
      OUT_RING(ring, bin | A5XX_RB_CNTL_BYPASS);
      rd_gmem_emit_mrt(ring, device, render, layout, false);
      rd_gmem_blit(ring, device, render, layout, false);
      OUT_WFI5(ring);
   }
   OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
   OUT_RING(ring, bin);
   rd_gmem_emit_mrt(ring, device, render, layout, true);
}

VkResult
rd_try_gmem_fp16_subpasses(struct rd_device *device, const struct rd_render *src,
                           const struct rd_render *dst, struct rd_submit_window *window)
{
   enum { MAX_DRAWS = 64 };
   const bool prototype = debug_get_option_local_read_prototype();
   assert(src->gmem_subpass_role == RD_GMEM_SUBPASS_PRODUCER &&
          dst->gmem_subpass_role == RD_GMEM_SUBPASS_CONSUMER);
   unsigned draws = util_dynarray_num_elements(&src->draws, struct rd_draw);
   if (rd_render_color_none(src) || rd_render_color_none(dst))
      return VK_NOT_READY;
   if (!rd_gmem_enabled(device) || debug_get_option_gmem_stop() > 0 ||
       !device->gmem_size_valid || !device->gmem_base || (device->gmem_base & 0xfff) ||
       device->gmem_base >= (UINT64_C(1) << 49) ||
       device->gmem_size > (UINT64_C(1) << 49) - device->gmem_base ||
       fd_device_version(device->fd) < FD_VERSION_SOFTPIN ||
       !device->info.gmem_align_w || !device->info.gmem_align_h ||
        !rd_local_read_draw_count_valid(draws,
           util_dynarray_num_elements(&dst->draws, struct rd_draw), prototype) ||
        !rd_gmem_fp16_view(src, VK_FORMAT_R16G16B16A16_SFLOAT) ||
        !dst->color[0].view ||
        !rd_local_read_format_pair_valid(VK_FORMAT_R16G16B16A16_SFLOAT,
                                        dst->color[0].view->vk.format, prototype) ||
        !rd_gmem_fp16_view(dst, dst->color[0].view->vk.format) ||
       rd_render_needs_query_accounting(device, src) || rd_render_needs_query_accounting(device, dst))
      return VK_NOT_READY;

   const struct vk_image_view *sv = &src->color[0].view->vk, *dv = &dst->color[0].view->vk;
   const struct rd_image *si = container_of(sv->image, struct rd_image, vk);
   const struct rd_image *di = container_of(dv->image, struct rd_image, vk);
   const VkImageUsageFlags2KHR src_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
   if (si->vk.create_flags || si->vk.external_handle_types || si->vk.wsi_legacy_scanout ||
       (si->vk.usage & ~src_usage) || si->memory->bo->handle == di->memory->bo->handle ||
       sv->extent.width != dv->extent.width || sv->extent.height != dv->extent.height ||
       (!src->gmem_discard && src->color[0].store != VK_ATTACHMENT_STORE_OP_STORE) ||
       dst->color[0].load != VK_ATTACHMENT_LOAD_OP_LOAD ||
       dst->color[0].store != VK_ATTACHMENT_STORE_OP_STORE)
      return VK_NOT_READY;
   if (src->color[0].load != VK_ATTACHMENT_LOAD_OP_LOAD && src->color[0].load != VK_ATTACHMENT_LOAD_OP_CLEAR)
      return VK_NOT_READY;

   const VkRect2D *area = &src->area;
   if (area->offset.x != dst->area.offset.x || area->offset.y != dst->area.offset.y ||
       area->extent.width != dst->area.extent.width || area->extent.height != dst->area.extent.height ||
       area->offset.x < 0 || area->offset.y < 0 || !area->extent.width || !area->extent.height ||
       (uint64_t)area->offset.x + area->extent.width > sv->extent.width ||
       (uint64_t)area->offset.y + area->extent.height > sv->extent.height)
      return VK_NOT_READY;

   const struct rd_draw *convert = util_dynarray_begin(&dst->draws);
   uint32_t slot;
   if (!convert->vertex_count || !convert->instance_count || !rd_gmem_fp16_draw(convert, si, di, &slot))
      return VK_NOT_READY;
   util_dynarray_foreach(&src->draws, struct rd_draw, draw) {
      if (!rd_gmem_fp16_draw(draw, si, di, NULL))
         return VK_NOT_READY;
   }

   const struct fd_dev_info *info = &device->info;
   uint32_t minx = area->offset.x & ~(info->gmem_align_w - 1);
   uint32_t miny = area->offset.y & ~(info->gmem_align_h - 1);
   uint32_t maxx = MIN2(align(area->offset.x + area->extent.width, info->gmem_align_w), sv->extent.width);
   uint32_t maxy = MIN2(align(area->offset.y + area->extent.height, info->gmem_align_h), sv->extent.height);
   struct rd_gmem_layout a;
   if (!rd_gmem_layout_init(&a, 12, maxx - minx, maxy - miny, info, device->gmem_size))
      return VK_NOT_READY;
   a.cpp = 8;
   struct rd_gmem_layout b = { .bin_w = a.bin_w, .bin_h = a.bin_h, .cpp = 4,
      .cbuf_base = a.bin_w * a.bin_h * a.cpp };
   /* The A506's 64x32 tile alignment keeps the second target 16 KiB aligned. */
   if (b.cbuf_base % (16 * 1024) || !rd_gmem_layout_fits(&b, device->gmem_size))
      return VK_NOT_READY;

   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0, FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   struct fd_ringbuffer *produce = fd_submit_new_ringbuffer(submit, 0, FD_RINGBUFFER_GROWABLE);
   struct fd_ringbuffer *consume = fd_submit_new_ringbuffer(submit, 0, FD_RINGBUFFER_GROWABLE);
   VkResult result = VK_ERROR_OUT_OF_HOST_MEMORY;
   if (!ring || !produce || !consume)
      goto fail;
   uint32_t *initial_ring_start = ring->start;

   struct rd_gmem_draw_seg src_bounds[MAX_DRAWS], dst_bounds;
   unsigned nr = 0;
   struct rd_gfx_program_cache cache = {0};
   const struct rd_draw *previous = NULL;
   util_dynarray_foreach(&src->draws, struct rd_draw, draw) {
      if (!draw->vertex_count || !draw->instance_count)
         continue;
      if (prototype && previous && rd_gmem_draw_needs_idle(previous, draw))
         OUT_WFI5(produce);
       if (rd_gfx_draw(produce, device, src, draw, &cache, true, UINT32_MAX, false)) {
         rd_gmem_draw_bounds(src, draw, &src_bounds[nr++]);
         previous = draw;
      }
   }
    if (!rd_gfx_draw(consume, device, dst, convert, NULL, true, slot, false)) {
      result = VK_NOT_READY;
      goto fail;
   }
   rd_gmem_draw_bounds(dst, convert, &dst_bounds);

   rd_gfx_restore(ring, device);
   rd_gfx_depth_buffer(ring, src);
   OUT_PKT7(ring, CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_CNTL, 1);
   OUT_RING(ring, 0x00000080);
   OUT_PKT4(ring, REG_A5XX_PC_POWER_CNTL, 1);
   OUT_RING(ring, info->num_sp_cores - 1);
   OUT_PKT4(ring, REG_A5XX_VFD_POWER_CNTL, 1);
   OUT_RING(ring, info->num_sp_cores - 1);
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_RB_CCU_CNTL, 1);
   OUT_RING(ring, 0x7c13c080);
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(GMEM));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, CP_SET_RENDER_MODE_3_GMEM_ENABLE);
   OUT_RING(ring, 0x1);
   rd_gmem_emit_msaa_once(ring);
   rd_gmem_emit_mrt_disabled(ring);

   unsigned tiles = 0, stores = 0;
   int64_t timer_start = 0;
   struct fd_bo *timer = rd_render_timer_prepare(device, ring, &timer_start, dv->format,
      area->extent.width, area->extent.height);
   for (uint32_t y = miny; y < maxy; y += a.bin_h) {
      for (uint32_t x = minx; x < maxx; x += a.bin_w) {
         uint32_t w = MIN2(a.bin_w, maxx - x), h = MIN2(a.bin_h, maxy - y);
         bool write = rd_gmem_tile_has_draws(src_bounds, nr, x, y, w, h);
         bool read = rd_gmem_tile_has_draws(&dst_bounds, 1, x, y, w, h);
         if (!write && !read)
            continue;
         rd_gmem_emit_tile(ring, device, x, y, w, h, false, 0, 0, NULL);

         bool edge = x < (uint32_t)area->offset.x || y < (uint32_t)area->offset.y ||
            x + w > area->offset.x + area->extent.width || y + h > area->offset.y + area->extent.height;
         rd_gmem_bind_tile_target(ring, device, src, &a, edge || src->color[0].load == VK_ATTACHMENT_LOAD_OP_LOAD);
         if (write)
            rd_gmem_emit_draw_ib(ring, produce);
         if (write && !src->gmem_discard) {
            rd_gmem_blit(ring, device, src, &a, true);
            stores++;
         }
         if (read) {
            /* Make the RB's GMEM writes visible through UCHE. The same
             * texture address is reused, so evict the preceding tile. */
            rd_event(ring, device, PC_CCU_FLUSH_COLOR_TS, true);
            rd_flush(device, ring);
            OUT_PKT4(ring, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
            for (unsigned j = 0; j < 4; j++)
               OUT_RING(ring, 0);
            OUT_RING(ring, 0x00000012);
            OUT_WFI5(ring);

            rd_gmem_bind_tile_target(ring, device, dst, &b, true);
            rd_gmem_emit_draw_ib(ring, consume);
            const uint32_t coords[4] = { 0, x, y, 0 };
            rd_gfx_const(ring, SB4_FS_SHADER, RD_GFX_VIEW_DWORD, 4, coords);
            rd_emit_gmem_fp16_input(ring, slot, device->gmem_base, a.bin_w, a.bin_h, a.bin_w * a.cpp);
            rd_gfx_draw_auto(ring, convert, false);
            rd_gmem_blit(ring, device, dst, &b, true);
         }
         OUT_WFI5(ring);
         tiles++;
      }
   }
   rd_event(ring, device, PC_CCU_FLUSH_COLOR_TS, true);
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BYPASS));
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, 0);
   rd_flush(device, ring);
   if (timer)
      rd_render_timestamp_emit(ring, timer, 16);
   rd_submit_classify_render(device, submit, src, NULL);
   rd_submit_classify_render(device, submit, dst, NULL);
   fd_ringbuffer_del(produce);
   fd_ringbuffer_del(consume);
   if (debug_get_option_gmem_dump())
      fprintf(stderr, "RADISH_GMEM_FP16_SUBPASS tiles=%u bin=%ux%u source_stores=%u\n",
              tiles, a.bin_w, a.bin_h, stores);
   device->render_timing_bo = timer;
   device->render_timing_start_ns = timer_start;
   device->render_timing_gmem = true;
   result = rd_finish_window_submit(device, submit, ring, window, initial_ring_start, true);
   device->render_timing_bo = NULL;
   if (timer) {
      if (!window)
         rd_render_timing_report(device, timer, timer_start, true, result);
      fd_bo_del(timer);
   }
   return result;

fail:
   if (produce)
      fd_ringbuffer_del(produce);
   if (consume)
      fd_ringbuffer_del(consume);
   if (ring)
      fd_ringbuffer_del(ring);
   fd_submit_del(submit);
   return result;
}

static const struct rd_draw *
rd_gmem_first_clear(struct rd_device *device, const struct rd_render *render)
{
   util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
      if (!draw->vertex_count || !draw->instance_count)
         continue;
      if (draw->pipeline != device->clear_pipeline || draw->indexed || draw->indirect ||
          draw->vertex_count != 4 || draw->instance_count != 1 || draw->first_vertex ||
          draw->first_instance || draw->rasterizer_discard || draw->cull != VK_CULL_MODE_NONE ||
          draw->ds.depth.test_enable || draw->ds.stencil.test_enable ||
          draw->cb.attachments[0].write_mask != 0xf || draw->cb.attachments[0].blend_enable ||
          draw->alpha_to_coverage || !(draw->sample_mask & 1))
         return NULL;
      const float full_rect[4] = {-1, -1, 1, 1};
      if (memcmp(&draw->push[4], full_rect, sizeof(full_rect)))
         return NULL;
      return draw;
   }
   return NULL;
}

static bool
rd_gmem_clear_covers_tile(const struct rd_draw *clear, uint32_t x, uint32_t y,
                         uint32_t width, uint32_t height)
{
   if (!clear)
      return false;
   return clear->viewport.width > 0 && clear->viewport.height > 0 &&
      clear->viewport.x <= x && clear->viewport.y <= y &&
      clear->viewport.x + clear->viewport.width >= (uint64_t)x + width &&
      clear->viewport.y + clear->viewport.height >= (uint64_t)y + height &&
      clear->scissor.offset.x <= (int64_t)x && clear->scissor.offset.y <= (int64_t)y &&
      (int64_t)clear->scissor.offset.x + clear->scissor.extent.width >= (int64_t)x + width &&
      (int64_t)clear->scissor.offset.y + clear->scissor.extent.height >= (int64_t)y + height;
}

VkResult
rd_execute_render_gmem(struct rd_device *device, const struct rd_render *render,
                       struct rd_submit_window *window)
{
   const struct rd_image_view *view = render->color[0].view;
   const struct rd_image *image = container_of(view->vk.image, struct rd_image, vk);
   const struct fd_dev_info *info = &device->info;
   VkExtent3D extent = vk_image_mip_level_extent(&image->vk, view->vk.base_mip_level);
   if (!rd_area_fits(render->area, extent.width, extent.height))
      return VK_ERROR_UNKNOWN;
   uint32_t minx = render->area.offset.x & ~(info->gmem_align_w - 1);
   uint32_t miny = render->area.offset.y & ~(info->gmem_align_h - 1);
   uint32_t area_maxx = render->area.offset.x + render->area.extent.width;
   uint32_t area_maxy = render->area.offset.y + render->area.extent.height;
   uint32_t maxx = MIN2(align(area_maxx, info->gmem_align_w), extent.width);
   uint32_t maxy = MIN2(align(area_maxy, info->gmem_align_h), extent.height);
   uint32_t width = maxx - minx;
   uint32_t height = maxy - miny;

   struct rd_gmem_layout l;
   if (!rd_gmem_layout_init(&l, image->texel_size, width, height,
                             info, device->gmem_size)) {
      const struct rd_hw_binning_diag diag = { .reason = "gmem_layout" };
      rd_gmem_hw_binning_report(&diag, false);
      return rd_execute_render_direct(device, render, window, NULL);
   }

   uint32_t nbins_x = DIV_ROUND_UP(width, l.bin_w);
   uint32_t nbins_y = DIV_ROUND_UP(height, l.bin_h);

   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   uint32_t *initial_ring_start = ring->start;

   struct fd_ringbuffer *draw_ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_GROWABLE);
   if (!draw_ring) {
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   VkResult result = VK_SUCCESS;
   size_t ndraws = util_dynarray_num_elements(&render->draws, struct rd_draw);
   struct rd_gmem_draw_seg *segs = calloc(ndraws, sizeof(*segs));
   if (!segs) {
      fd_ringbuffer_del(draw_ring);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   size_t nr_segs = 0;
   bool cull = debug_get_option_gmem_cull();
   bool viewport_reuse = cull && debug_get_option_gmem_viewport_reuse();
   struct rd_gfx_program_cache program_cache = {0};
   uint64_t candidates = 0, skipped = 0, draw_ibs = 0;
   uint64_t viewport_updates = 0, viewport_reuses = 0, state_waits = 0;
   util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
      const struct rd_draw *d = draw;
      struct rd_draw indirect;
      if (d->indirect) {
         indirect = *d;
         result = rd_resolve_draw_indirect(device, &indirect);
         if (result != VK_SUCCESS)
            break;
         d = &indirect;
      }
      if (!d->vertex_count || !d->instance_count)
         continue;
      struct rd_gmem_draw_seg *seg = &segs[nr_segs];
      seg->resolved_draw = *d;
      seg->draw = &seg->resolved_draw;
      rd_gmem_draw_bounds(render, d, seg);
      seg->first_chunk = fd_ringbuffer_cmd_count(draw_ring) - 1;
      seg->first_offset = draw_ring->cur - draw_ring->start;
      const struct rd_gfx_pipeline *cached = program_cache.pipeline;
      program_cache.resources_changed = false;
      rd_gfx_draw(draw_ring, device, render, d, &program_cache,
                  !viewport_reuse, UINT32_MAX, false);
      seg->last_chunk = fd_ringbuffer_cmd_count(draw_ring) - 1;
      seg->last_offset = draw_ring->cur - draw_ring->start;
      if (program_cache.pipeline != cached || program_cache.resources_changed)
         seg->cullable = false;
      nr_segs++;
   }
   if (result != VK_SUCCESS) {
      fd_ringbuffer_del(draw_ring);
      free(segs);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return result;
   }
   struct rd_vsc_pipe vsc_pipes[16] = {0};
   uint32_t tpp_x = 0, tpp_y = 0, pipe_cols = 0;
   struct rd_hw_binning_diag diag = { .reason = "disabled" };
   bool hw_binning = false;
   if (debug_get_option_gmem_hw_binning()) {
      diag.reason = "too_few_tiles";
      if (nbins_x * nbins_y > 2) {
         diag.reason = "nonzero_origin";
         if (minx == 0 && miny == 0) {
            diag.reason = "no_draws";
            if (nr_segs > 0) {
               diag.reason = "vsc_layout";
               hw_binning = rd_gmem_vsc_layout(vsc_pipes, nbins_x, nbins_y,
                                               &tpp_x, &tpp_y, &pipe_cols);
            }
         }
      }
   }
   for (size_t i = 0; hw_binning && i < nr_segs; i++) {
      const struct rd_gfx_pipeline *gfx = segs[i].draw->pipeline->gfx;
      if (!gfx->vs_binning.bo) {
         diag.reason = "binning_vs_unavailable";
         hw_binning = false;
      } else if (gfx->vs.writes_memory) {
         /* Binning replays the VS: never duplicate memory writes. */
         diag.reason = "vs_side_effects";
         hw_binning = false;
      } else if (!rd_stage_resources_ready(gfx->vs.res, gfx->vs_binning.v,
                                            segs[i].draw->descriptors[0])) {
         diag.reason = "vs_resources";
         hw_binning = false;
      }
   }
   if (hw_binning) {
      diag.reason = "vsc_alloc_failed";
      hw_binning = rd_init_vsc(device);
   }

   rd_gfx_restore(ring, device);
   /* bisect probe: honored only when RADISH_GMEM_STOP is set to a stage
    * __LINE__ (see RD_GMEM_STAGE); unset means run the full GMEM path */
   long stop_at = debug_get_option_gmem_stop();
#define RD_GMEM_STAGE(name) if (stop_at && stop_at == __LINE__) { \
      rd_flush(device, ring); \
      fd_ringbuffer_del(draw_ring); \
      free(segs); \
      return rd_finish_window_submit(device, submit, ring, window, \
                                     initial_ring_start, true); }

   if (debug_get_option_gmem_dump()) {
      fprintf(stderr, "radish gmem: bin=%ux%u tiles=%ux%u cpp=%u base=0x%"
              PRIx64 " load=%d store=%d\n", l.bin_w, l.bin_h, nbins_x,
              nbins_y, l.cpp, device->gmem_base,
              render->color[0].load == VK_ATTACHMENT_LOAD_OP_LOAD,
              render->color[0].store == VK_ATTACHMENT_STORE_OP_STORE);
   }

   RD_GMEM_STAGE(gmem_mode)
   if (hw_binning) {
      result = rd_gmem_run_binning(device, render, segs, nr_segs, width, height,
                                    l.bin_w, l.bin_h, vsc_pipes, &hw_binning, &diag);
      if (result != VK_SUCCESS) {
         rd_gmem_hw_binning_report(&diag, false);
         fd_ringbuffer_del(draw_ring);
         free(segs);
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
         return result;
      }
   }
   if (hw_binning) {
      /* Re-record consumers only after the VSC counts are known safe.
       * Keep the normal stream until allocation succeeds, for fallback. */
      struct fd_ringbuffer *consumer = fd_submit_new_ringbuffer(submit, 0,
         FD_RINGBUFFER_GROWABLE);
      if (!consumer) {
         diag.reason = "consumer_alloc_failed";
         hw_binning = false;
      } else {
         program_cache = (struct rd_gfx_program_cache) {
            .use_visibility = debug_get_option_gmem_hw_binning_consume(),
         };
         for (size_t i = 0; i < nr_segs; i++) {
            /* Match the binning pass: empty draws are omitted from both streams. */
            if (segs[i].maxx <= segs[i].minx || segs[i].maxy <= segs[i].miny)
               continue;
            if (!rd_gfx_draw(consumer, device, render, segs[i].draw, &program_cache,
                              true, UINT32_MAX, false)) {
               diag.reason = "consumer_draw_failed";
               rd_gmem_hw_binning_report(&diag, false);
               fd_ringbuffer_del(consumer);
               fd_ringbuffer_del(draw_ring);
               free(segs);
               fd_ringbuffer_del(ring);
               fd_submit_del(submit);
               return VK_ERROR_DEVICE_LOST;
            }
         }
         fd_ringbuffer_del(draw_ring);
         draw_ring = consumer;
      }
   }
   if (hw_binning) {
      cull = false;
      viewport_reuse = false;
   }

   rd_gmem_hw_binning_report(&diag, hw_binning);

   /* tile init: GMEM render mode, one MRT in on-chip memory */
   OUT_PKT7(ring, CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_CNTL, 1);
   OUT_RING(ring, 0x00000080);
   OUT_PKT4(ring, REG_A5XX_PC_POWER_CNTL, 1);
   OUT_RING(ring, info->num_sp_cores - 1);
   OUT_PKT4(ring, REG_A5XX_VFD_POWER_CNTL, 1);
   OUT_RING(ring, info->num_sp_cores - 1);
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_RB_CCU_CNTL, 1);
   OUT_RING(ring, 0x7c13c080);
   OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
   OUT_RING(ring, A5XX_RB_CNTL_WIDTH(l.bin_w) | A5XX_RB_CNTL_HEIGHT(l.bin_h));
   OUT_PKT4(ring, REG_A5XX_VPC_SO_OVERRIDE, 1);
   OUT_RING(ring, 0);
   /* this shape matches the a5xx critical packet from the vince KGSL
    * kernel (adreno_a5xx_packets.h): mode dword 1, second-buffer length 1 */
   RD_GMEM_STAGE(gmem_mode)
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(GMEM));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, CP_SET_RENDER_MODE_3_GMEM_ENABLE);
   OUT_RING(ring, 0x1);
   rd_gmem_emit_msaa_once(ring);
   /* stencil/register state that never changes across tiles is written here
    * rather than repeated for each tile */
   rd_gmem_emit_mrt_disabled(ring);

   bool load = render->color[0].load == VK_ATTACHMENT_LOAD_OP_LOAD;
   bool store = render->color[0].store == VK_ATTACHMENT_STORE_OP_STORE;
   bool damage_tiles = !hw_binning && debug_get_option_gmem_damage_tiles() && load && store;
   if (damage_tiles) {
      for (size_t i = 0; i < nr_segs; i++) {
         const struct rd_gfx_pipeline *gfx = segs[i].draw->pipeline->gfx;
         if (gfx->vs.res->resource_count || !gfx->fs.v->has_no_side_effects) {
            damage_tiles = false;
            break;
         }
      }
   }
   uint32_t untouched_tiles = 0;
   const struct rd_draw *first_clear = rd_gmem_first_clear(device, render);
   bool elide_clear_load = debug_get_option_gmem_elide_clear_load();
   uint32_t elidable_loads = 0, actual_loads = 0;
   const struct rd_draw *previous = NULL;
   int64_t timer_start = 0;
   struct fd_bo *timer_bo = stop_at > 0 ? NULL : rd_render_timer_prepare(device, ring,
      &timer_start, view->vk.format, width, height);

   for (uint32_t ty = 0; ty < nbins_y && result == VK_SUCCESS; ty++) {
      for (uint32_t tx = 0; tx < nbins_x; tx++) {
         uint32_t x1 = minx + tx * l.bin_w;
         uint32_t y1 = miny + ty * l.bin_h;
         uint32_t tw = MIN2(l.bin_w, maxx - x1);
         uint32_t th = MIN2(l.bin_h, maxy - y1);
         if (tw == 0 || th == 0)
            continue;
         if (damage_tiles && !rd_gmem_tile_has_draws(segs, nr_segs, x1, y1, tw, th)) {
            untouched_tiles++;
            continue;
         }

          uint32_t pipe = 0, slot = 0;
          if (hw_binning) {
             pipe = (ty / tpp_y) * pipe_cols + (tx / tpp_x);
             slot = (ty % tpp_y) * vsc_pipes[pipe].w + (tx % tpp_x);
          }
          rd_gmem_emit_tile(ring, device, x1, y1, tw, th, hw_binning,
                            pipe, slot, vsc_pipes);

         RD_GMEM_STAGE(tile_prep)
         bool preserve = x1 < (uint32_t)render->area.offset.x ||
                         y1 < (uint32_t)render->area.offset.y ||
                         x1 + tw > area_maxx || y1 + th > area_maxy;
         bool clear_covers = load && !preserve &&
            rd_gmem_clear_covers_tile(first_clear, x1, y1, tw, th);
         elidable_loads += clear_covers;
         if ((load && !(elide_clear_load && clear_covers)) || preserve) {
            actual_loads++;
            OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
            OUT_RING(ring, A5XX_RB_CNTL_WIDTH(l.bin_w) |
                              A5XX_RB_CNTL_HEIGHT(l.bin_h) | A5XX_RB_CNTL_BYPASS);
            rd_gmem_emit_mrt(ring, device, render, &l, false);
            RD_GMEM_STAGE(restore_mrt)
            uint32_t detail = rd_render_detail_begin(ring, timer_bo, RD_RENDER_DETAIL_LOAD, 0);
            rd_gmem_blit(ring, device, render, &l, false);
            rd_render_detail_end(ring, timer_bo, detail);
         }

         RD_GMEM_STAGE(restore_done)
         /* GMEM as render target */
         OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
         OUT_RING(ring, A5XX_RB_CNTL_WIDTH(l.bin_w) | A5XX_RB_CNTL_HEIGHT(l.bin_h));
         rd_gmem_emit_mrt(ring, device, render, &l, true);

         candidates += nr_segs;
         if (cull) {
            int64_t tmaxx = (int64_t)x1 + tw;
            int64_t tmaxy = (int64_t)y1 + th;
            for (size_t s = 0; s < nr_segs; s++) {
               const struct rd_gmem_draw_seg *seg = &segs[s];
               if (seg->cullable &&
                   (seg->maxx <= seg->minx || seg->maxy <= seg->miny ||
                    seg->maxx <= x1 || seg->minx >= tmaxx ||
                    seg->maxy <= y1 || seg->miny >= tmaxy)) {
                  skipped++;
                  continue;
               }
               if (viewport_reuse) {
                  const struct rd_draw *draw = seg->draw;
                  if (seg->maxx <= seg->minx || seg->maxy <= seg->miny) {
                     previous = NULL;
                  } else {
                     if (!previous ||
                         memcmp(&previous->viewport, &draw->viewport, sizeof(draw->viewport))) {
                        rd_gfx_viewport(ring, &draw->viewport);
                        viewport_updates++;
                     } else {
                        viewport_reuses++;
                        if (rd_gmem_draw_needs_idle(previous, draw)) {
                           OUT_WFI5(ring);
                           state_waits++;
                        }
                     }
                     previous = draw;
                  }
               }
               uint32_t detail = rd_render_detail_begin(ring, timer_bo,
                  seg->draw->pipeline == device->clear_pipeline ?
                     RD_RENDER_DETAIL_CLEAR : RD_RENDER_DETAIL_DRAW, s);
               draw_ibs += rd_gmem_emit_draw_seg(ring, draw_ring, seg);
               rd_render_detail_end(ring, timer_bo, detail);
            }
         } else {
            draw_ibs += fd_ringbuffer_cmd_count(draw_ring);
            rd_gmem_emit_draw_ib(ring, draw_ring);
         }

         if (store) {
            uint32_t detail = rd_render_detail_begin(ring, timer_bo, RD_RENDER_DETAIL_STORE, 0);
            rd_gmem_blit(ring, device, render, &l, true);
            rd_render_detail_end(ring, timer_bo, detail);
         }
      }
   }

   if (debug_get_option_gmem_dump()) {
      fprintf(stderr, "radish gmem cull: draws=%zu chunks=%u candidates=%" PRIu64
              " skipped=%" PRIu64 " ibs=%" PRIu64 " enabled=%u\n",
              nr_segs, fd_ringbuffer_cmd_count(draw_ring), candidates, skipped,
              draw_ibs, cull);
      fprintf(stderr, "radish gmem viewport: updates=%" PRIu64 " reuses=%" PRIu64
              " state_waits=%" PRIu64 " enabled=%u\n",
              viewport_updates, viewport_reuses, state_waits, viewport_reuse);
      fprintf(stderr, "radish gmem loads: actual=%u elidable=%u enabled=%u\n",
              actual_loads, elidable_loads, elide_clear_load);
      fprintf(stderr, "radish gmem damage: skipped_tiles=%u enabled=%u\n",
              untouched_tiles, damage_tiles);
   }
   fd_ringbuffer_del(draw_ring);
   free(segs);
   if (result == VK_SUCCESS) {
      OUT_PKT7(ring, CP_SKIP_IB2_ENABLE_GLOBAL, 1);
      OUT_RING(ring, 0);
      rd_event(ring, device, PC_CCU_FLUSH_COLOR_TS, true);
      rd_event(ring, device, PC_CCU_FLUSH_DEPTH_TS, true);
      OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
      OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BYPASS));
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      rd_flush(device, ring);
      if (timer_bo)
         rd_render_timestamp_emit(ring, timer_bo, 16);
      rd_submit_classify_render(device, submit, render, NULL);
      if (timer_bo && debug_get_option_readonly_bo_tracking() &&
          fd_device_version(device->fd) >= FD_VERSION_SOFTPIN)
         fd_submit_set_bo_access(submit, timer_bo, FD_RELOC_FLAGS_INIT);
      device->render_timing_bo = timer_bo;
      device->render_timing_start_ns = timer_start;
      device->render_timing_gmem = true;
      result = rd_finish_window_submit(device, submit, ring, window,
                                       initial_ring_start, true);
      device->render_timing_bo = NULL;
      if (timer_bo && !window)
         rd_render_timing_report(device, timer_bo, timer_start, true, result);
      if (result == VK_SUCCESS)
         result = rd_render_resolves(device, render);
   } else {
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
   }
   if (timer_bo)
      fd_bo_del(timer_bo);
   return result;
}

