#include "rd_graphics_internal.h"
#include "rd_graphics_helpers.h"

/* Depth (D16, D32F, D24S8 with its interleaved stencil) and a stencil-only
 * S8 buffer (as a separate stencil). */
void
rd_gfx_depth_buffer(struct fd_ringbuffer *ring, const struct rd_render *render)
{
   const struct rd_image_view *dview = render->depth.view ? render->depth.view : render->stencil.view;
   enum a5xx_depth_format fmt = DEPTH5_NONE;
   const struct rd_image *image = NULL;
   const struct rd_image_level *level = NULL;
   VkDeviceSize offset = 0;
   bool separate_stencil = false;
   if (dview) {
      image = container_of(dview->vk.image, struct rd_image, vk);
      level = &image->levels[dview->vk.base_mip_level];
      offset = image->memory_offset + level->offset +
               (VkDeviceSize)dview->vk.base_array_layer * level->array_pitch;
      switch (dview->vk.format) {
      case VK_FORMAT_D16_UNORM: fmt = DEPTH5_16; break;
      case VK_FORMAT_D32_SFLOAT: fmt = DEPTH5_32; break;
      case VK_FORMAT_D24_UNORM_S8_UINT:
      case VK_FORMAT_X8_D24_UNORM_PACK32: fmt = DEPTH5_24_8; break;
      case VK_FORMAT_S8_UINT:
         /* the separate stencil buffer is only used with a depth format
          * programmed (found with a per-pixel stencil probe); depth tests
          * are off for an image without depth, so the depth unit does not
          * touch it */
         separate_stencil = true;
         fmt = DEPTH5_32;
         break;
      default: break;
      }
   }
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_BUFFER_INFO, 5);
   OUT_RING(ring, A5XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(fmt));
   if (fmt != DEPTH5_NONE) {
      OUT_RELOC(ring, image->memory->bo, offset, 0, 0);
      OUT_RING(ring, A5XX_RB_DEPTH_BUFFER_PITCH(level->row_pitch));
      OUT_RING(ring, A5XX_RB_DEPTH_BUFFER_ARRAY_PITCH(level->array_pitch));
   } else {
      for (unsigned i = 0; i < 4; i++)
         OUT_RING(ring, 0);
   }
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_DEPTH_BUFFER_INFO, 1);
   OUT_RING(ring, A5XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(fmt));
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_FLAG_BUFFER_BASE, 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_LRZ_BUFFER_BASE, 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   if (separate_stencil) {
      OUT_PKT4(ring, REG_A5XX_RB_STENCIL_INFO, 5);
      OUT_RING(ring, A5XX_RB_STENCIL_INFO_SEPARATE_STENCIL);
      OUT_RELOC(ring, image->memory->bo, offset, 0, 0);
      OUT_RING(ring, A5XX_RB_STENCIL_PITCH(level->row_pitch));
      OUT_RING(ring, A5XX_RB_STENCIL_ARRAY_PITCH(level->array_pitch));
   } else {
      OUT_PKT4(ring, REG_A5XX_RB_STENCIL_INFO, 1);
      OUT_RING(ring, 0);
   }
}

static void
rd_gfx_sysmem_prep(struct fd_ringbuffer *ring, struct rd_device *device,
                   const struct rd_render *render, uint32_t width, uint32_t height,
                   uint32_t nr_samples)
{
   OUT_PKT7(ring, CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   OUT_RING(ring, 0);
   rd_event(ring, device, PC_CCU_INVALIDATE_COLOR, false);
   OUT_PKT4(ring, REG_A5XX_PC_POWER_CNTL, 1);
   OUT_RING(ring, device->info.num_sp_cores - 1);
   OUT_PKT4(ring, REG_A5XX_VFD_POWER_CNTL, 1);
   OUT_RING(ring, device->info.num_sp_cores - 1);
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_RB_CCU_CNTL, 1);
   OUT_RING(ring, 0x10000000);
   OUT_PKT4(ring, REG_A5XX_RB_CNTL, 1);
   OUT_RING(ring, A5XX_RB_CNTL_WIDTH(0) | A5XX_RB_CNTL_HEIGHT(0) | A5XX_RB_CNTL_BYPASS);

   OUT_PKT4(ring, REG_A5XX_GRAS_SC_WINDOW_SCISSOR_TL, 2);
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_TL_X(0) | A5XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(0));
   OUT_RING(ring, A5XX_GRAS_SC_WINDOW_SCISSOR_BR_X(width - 1) |
                  A5XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(height - 1));
   OUT_PKT4(ring, REG_A5XX_RB_RESOLVE_CNTL_1, 2);
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_1_X(0) | A5XX_RB_RESOLVE_CNTL_1_Y(0));
   OUT_RING(ring, A5XX_RB_RESOLVE_CNTL_2_X(width - 1) | A5XX_RB_RESOLVE_CNTL_2_Y(height - 1));
   OUT_PKT4(ring, REG_A5XX_RB_WINDOW_OFFSET, 1);
   OUT_RING(ring, A5XX_RB_WINDOW_OFFSET_X(0) | A5XX_RB_WINDOW_OFFSET_Y(0));
   OUT_PKT4(ring, REG_A5XX_VPC_SO_OVERRIDE, 1);
   OUT_RING(ring, 0);
   OUT_PKT7(ring, CP_SET_VISIBILITY_OVERRIDE, 1);
   OUT_RING(ring, 0x1);

   rd_gfx_depth_buffer(ring, render);

   for (unsigned i = 0; i < A5XX_MAX_RENDER_TARGETS; i++) {
      enum a5xx_color_fmt format = 0;
      enum a3xx_color_swap swap = WZYX;
      bool srgb = false, sint = false, uint = false;
      uint32_t stride = 0, size = 0;
      const struct rd_image *image = NULL;
      VkDeviceSize offset = 0;
      if (i < render->color_count && render->color[i].view) {
         const struct vk_image_view *view = &render->color[i].view->vk;
         image = container_of(view->image, struct rd_image, vk);
         enum pipe_format pformat = vk_format_to_pipe_format(view->format);
         format = rd5_pipe2color(pformat);
         swap = rd5_pipe2swap(pformat);
         srgb = util_format_is_srgb(pformat);
         sint = util_format_is_pure_sint(pformat);
         uint = util_format_is_pure_uint(pformat);
         const struct rd_image_level *level = &image->levels[view->base_mip_level];
         stride = level->row_pitch;
         size = level->array_pitch;
         offset = image->memory_offset + level->offset +
                  (VkDeviceSize)view->base_array_layer *
                  (image->vk.image_type == VK_IMAGE_TYPE_3D ? level->depth_pitch : level->array_pitch);
      }
      OUT_PKT4(ring, REG_A5XX_RB_MRT_BUF_INFO(i), 5);
      OUT_RING(ring, A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(format) |
                     A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(image ? image->native_layout.tile_mode : TILE5_LINEAR) |
                     A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(swap) |
                     COND(srgb, A5XX_RB_MRT_BUF_INFO_COLOR_SRGB));
      OUT_RING(ring, A5XX_RB_MRT_PITCH(stride));
      OUT_RING(ring, A5XX_RB_MRT_ARRAY_PITCH(size));
      if (image) {
         OUT_RELOC(ring, image->memory->bo, offset, 0, 0);
      } else {
         OUT_RING(ring, 0);
         OUT_RING(ring, 0);
      }
      OUT_PKT4(ring, REG_A5XX_SP_FS_MRT_REG(i), 1);
      OUT_RING(ring, A5XX_SP_FS_MRT_REG_COLOR_FORMAT(format) |
                     COND(sint, A5XX_SP_FS_MRT_REG_COLOR_SINT) |
                     COND(uint, A5XX_SP_FS_MRT_REG_COLOR_UINT) |
                     COND(srgb, A5XX_SP_FS_MRT_REG_COLOR_SRGB));
      OUT_PKT4(ring, REG_A5XX_RB_MRT_FLAG_BUFFER(i), 4);
      for (unsigned j = 0; j < 4; j++)
         OUT_RING(ring, 0);
   }

   enum a3xx_msaa_samples samples = nr_samples == 4 ? MSAA_FOUR : MSAA_ONE;
   bool single = samples == MSAA_ONE;
   OUT_PKT4(ring, REG_A5XX_TPL1_TP_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_TPL1_TP_RAS_MSAA_CNTL_SAMPLES(samples));
   OUT_RING(ring, A5XX_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(samples) |
                  COND(single, A5XX_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE));
   OUT_PKT4(ring, REG_A5XX_RB_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_RB_RAS_MSAA_CNTL_SAMPLES(samples));
   OUT_RING(ring, A5XX_RB_DEST_MSAA_CNTL_SAMPLES(samples) |
                  COND(single, A5XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE));
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_RAS_MSAA_CNTL, 2);
   OUT_RING(ring, A5XX_GRAS_SC_RAS_MSAA_CNTL_SAMPLES(samples));
   OUT_RING(ring, A5XX_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(samples) |
                  COND(single, A5XX_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE));
}

static void
rd_sample_count(struct fd_ringbuffer *ring, struct rd_device *device, struct fd_bo *bo,
                uint32_t offset)
{
   OUT_PKT4(ring, REG_A5XX_RB_SAMPLE_COUNT_CONTROL, 1);
   OUT_RING(ring, A5XX_RB_SAMPLE_COUNT_CONTROL_COPY);
   OUT_PKT4(ring, REG_A5XX_RB_SAMPLE_COUNT_ADDR, 2);
   OUT_RELOC(ring, bo, offset, 0, 0);
   rd_event(ring, device, ZPASS_DONE, false);
   OUT_WFI5(ring);
}

/* Queries inside a render take effect at their position among the draws.
 * Occlusion queries count samples from the GPU counter copied around each
 * draw; pipeline-statistics queries (begun before the render or inside it)
 * count vertices, primitives and vertex-shader invocations from the draw
 * parameters, and fragment-shader invocations from the sample counter. */
static void
rd_render_query_op(struct rd_device *device, const struct rd_render_query *op)
{
   struct rd_query_pool *pool = op->pool;
   struct rd_query_slot *slot = &pool->slots[op->query];
   bool stats = pool->vk.query_type == VK_QUERY_TYPE_PIPELINE_STATISTICS;
   mtx_lock(&pool->mutex);
   if (!op->end) {
      memset(slot->values, 0, sizeof(slot->values));
      slot->available = false;
      if (stats && !op->zero && !slot->active) {
         slot->active = true;
         list_addtail(&slot->active_link, &device->active_queries);
      }
   } else {
      if (stats && slot->active) {
         list_delinit(&slot->active_link);
         slot->active = false;
      }
      slot->available = true;
      cnd_broadcast(&pool->condition);
   }
   mtx_unlock(&pool->mutex);
}

static uint64_t
rd_primitive_count(VkPrimitiveTopology topology, uint32_t n, uint32_t patch)
{
   switch (topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return n;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return n / 2;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return n >= 2 ? n - 1 : 0;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return n / 3;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return n >= 3 ? n - 2 : 0;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return n / 4;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return n >= 4 ? n - 3 : 0;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return n / 6;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return n >= 6 ? (n - 4) / 2 : 0;
   case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return patch ? n / patch : 0;
   default: return 0;
   }
}

static void
rd_restart_counts(VkPrimitiveTopology topology, uint32_t patch, const uint8_t *indices,
                  uint32_t count, uint32_t index_size, uint64_t *vertices, uint64_t *primitives)
{
   uint32_t segment = 0;
   uint32_t restart = index_size == 1 ? UINT8_MAX :
                      index_size == 2 ? UINT16_MAX : UINT32_MAX;
   *vertices = *primitives = 0;
   for (uint32_t i = 0; i < count; i++) {
      uint32_t index;
      if (index_size == 1) {
         index = indices[i];
      } else if (index_size == 2) {
         uint16_t value;
         memcpy(&value, indices + (size_t)i * 2, sizeof(value));
         index = value;
      } else {
         memcpy(&index, indices + (size_t)i * 4, sizeof(index));
      }
      if (index == restart) {
         *primitives += rd_primitive_count(topology, segment, patch);
         segment = 0;
      } else {
         (*vertices)++;
         segment++;
      }
   }
   *primitives += rd_primitive_count(topology, segment, patch);
}

static VkResult
rd_draw_counts(struct rd_device *device, const struct rd_draw *draw,
               uint64_t *vertices, uint64_t *primitives)
{
   const struct vk_dynamic_graphics_state *dyn = &draw->pipeline->gfx->dynamic;
   *vertices = draw->vertex_count;
   *primitives = rd_primitive_count(dyn->ia.primitive_topology, draw->vertex_count,
                                    dyn->ts.patch_control_points);
   if (draw->indexed && dyn->ia.primitive_restart_enable) {
      const struct rd_buffer *buffer = draw->index_buffer;
      uint32_t index_size = draw->index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
      uint64_t first = (uint64_t)draw->first_index * index_size;
      uint64_t bytes = (uint64_t)draw->vertex_count * index_size;
      if (!buffer || !buffer->memory || !buffer->memory->bo ||
          (draw->index_type != VK_INDEX_TYPE_UINT16 && draw->index_type != VK_INDEX_TYPE_UINT32) ||
          draw->index_offset > buffer->vk.size || first > buffer->vk.size - draw->index_offset ||
          bytes > buffer->vk.size - draw->index_offset - first)
         return VK_ERROR_UNKNOWN;
      if (fd_bo_cpu_prep(buffer->memory->bo, device->pipe, FD_BO_PREP_READ))
         return VK_ERROR_DEVICE_LOST;
      const uint8_t *map = fd_bo_map(buffer->memory->bo);
      if (!map)
         return VK_ERROR_MEMORY_MAP_FAILED;
      const uint8_t *indices = map + buffer->offset + draw->index_offset + first;
      if (buffer->memory->cached)
         util_flush_inval_range((void *)indices, bytes);
      __sync_synchronize();
      rd_restart_counts(dyn->ia.primitive_topology, dyn->ts.patch_control_points,
         indices, draw->vertex_count, index_size, vertices, primitives);
   }
   *vertices *= draw->instance_count;
   *primitives *= draw->instance_count;
   return VK_SUCCESS;
}

static VkResult
rd_account_draw(struct rd_device *device, const struct rd_draw *draw, uint64_t samples,
                 uint64_t fragments)
{
   if (draw->occlusion_pool) {
      mtx_lock(&draw->occlusion_pool->mutex);
      draw->occlusion_pool->slots[draw->occlusion_query].values[0] += samples;
      mtx_unlock(&draw->occlusion_pool->mutex);
   }
   if (list_is_empty(&device->active_queries))
      return VK_SUCCESS;
   uint64_t vertices, primitives;
   VkResult result = rd_draw_counts(device, draw, &vertices, &primitives);
   if (result != VK_SUCCESS)
      return result;
   list_for_each_entry(struct rd_query_slot, slot, &device->active_queries, active_link) {
      struct rd_query_pool *pool = slot->pool;
      mtx_lock(&pool->mutex);
      slot->values[0] += vertices;   /* input assembly vertices */
      slot->values[1] += primitives; /* input assembly primitives */
      slot->values[2] += vertices;   /* vertex shader invocations */
      slot->values[5] += primitives; /* clipping invocations */
      slot->values[6] += primitives; /* clipping primitives */
      slot->values[7] += fragments;  /* fragment shader invocations */
      mtx_unlock(&pool->mutex);
   }
   return VK_SUCCESS;
}

static bool
rd_stats_need_fragments(const struct rd_query_pool *pool)
{
   return pool->vk.query_type == VK_QUERY_TYPE_PIPELINE_STATISTICS &&
          (pool->vk.pipeline_statistics & VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT);
}

bool
rd_render_needs_query_accounting(struct rd_device *device, const struct rd_render *render)
{
   if (!debug_get_option_query_free_render() ||
       !list_is_empty(&device->active_queries) || render->queries.size)
      return true;
   util_dynarray_foreach(&render->draws, struct rd_draw, draw)
      if (draw->occlusion_pool)
         return true;
   return false;
}

static VkResult
rd_create_sample_counters(struct rd_device *device, unsigned count,
                          struct fd_bo **out, uint64_t **values)
{
   *out = NULL;
   *values = NULL;
   uint64_t bytes = (uint64_t)count * 32;
   if (!bytes || bytes > UINT32_MAX - 4095)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct fd_bo *bo = fd_bo_new(device->fd, align64(bytes, 4096), 0, "radish-sample-counts");
   if (!bo)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   void *map = fd_bo_map(bo);
   if (!map) {
      fd_bo_del(bo);
      return VK_ERROR_MEMORY_MAP_FAILED;
   }
   memset(map, 0, bytes);
   *out = bo;
   *values = map;
   return VK_SUCCESS;
}

static bool rd_gmem_draw_needs_idle(const struct rd_draw *previous, const struct rd_draw *draw);

void
rd_submit_classify_render(struct rd_device *device, struct fd_submit *submit,
                           const struct rd_render *render, struct fd_bo *counters)
{
   if (!debug_get_option_readonly_bo_tracking() ||
       fd_device_version(device->fd) < FD_VERSION_SOFTPIN)
      return;
   util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
      const struct rd_gfx_shader *shaders[] = {&draw->pipeline->gfx->vs, &draw->pipeline->gfx->fs};
      for (unsigned stage = 0; stage < ARRAY_SIZE(shaders); stage++) {
         const struct rd_pipeline *resources = shaders[stage]->res;
         fd_submit_set_bo_access(submit, shaders[stage]->bo, FD_RELOC_READ);
         if (resources->private_bo)
            fd_submit_set_bo_access(submit, resources->private_bo, FD_RELOC_FLAGS_INIT);
         for (unsigned i = 0; i < resources->resource_count; i++) {
            if (!((resources->used_descriptors | resources->resource_usage.descriptors) &
                  (UINT64_C(1) << i)))
               continue;
            const struct rd_descriptor *descriptor = &draw->descriptors[stage][i];
            struct fd_bo *bo = NULL;
            if (descriptor->image_view) {
               struct rd_image *image = container_of(descriptor->image_view->vk.image, struct rd_image, vk);
               bo = image->memory ? image->memory->bo : NULL;
            } else if (descriptor->buffer) {
               bo = descriptor->buffer->memory ? descriptor->buffer->memory->bo : NULL;
            } else if (descriptor->buffer_view) {
               struct rd_buffer *buffer = container_of(descriptor->buffer_view->vk.buffer, struct rd_buffer, vk);
               bo = buffer->memory ? buffer->memory->bo : NULL;
            }
            if (!bo)
               continue;
            uint32_t access = descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
               descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
               descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
               descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ?
               FD_RELOC_FLAGS_INIT : FD_RELOC_READ;
            fd_submit_set_bo_access(submit, bo, access);
         }
      }
   }
   for (unsigned i = 0; i < render->color_count; i++) {
      const struct rd_image_view *views[] = {render->color[i].view, render->color[i].resolve};
      for (unsigned j = 0; j < ARRAY_SIZE(views); j++) {
         if (!views[j])
            continue;
         struct rd_image *image = container_of(views[j]->vk.image, struct rd_image, vk);
         if (image->memory)
            fd_submit_set_bo_access(submit, image->memory->bo, FD_RELOC_FLAGS_INIT);
      }
   }
   const struct rd_image_view *views[] = {render->depth.view, render->stencil.view};
   for (unsigned i = 0; i < ARRAY_SIZE(views); i++) {
      if (!views[i])
         continue;
      struct rd_image *image = container_of(views[i]->vk.image, struct rd_image, vk);
      if (image->memory)
         fd_submit_set_bo_access(submit, image->memory->bo, FD_RELOC_FLAGS_INIT);
   }
   fd_submit_set_bo_access(submit, device->control, FD_RELOC_FLAGS_INIT);
   if (counters)
      fd_submit_set_bo_access(submit, counters, FD_RELOC_FLAGS_INIT);
}

void
rd_render_timestamp_emit(struct fd_ringbuffer *ring, struct fd_bo *bo, unsigned offset)
{
   OUT_PKT7(ring, CP_EVENT_WRITE, 4);
   OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(RB_DONE_TS) | CP_EVENT_WRITE_0_TIMESTAMP);
   OUT_RELOC(ring, bo, offset, 0, 0);
   OUT_RING(ring, 0);
}

struct fd_bo *
rd_render_timer_prepare(struct rd_device *device, struct fd_ringbuffer *ring, int64_t *start,
                        uint32_t format, uint32_t width, uint32_t height)
{
   static unsigned samples;
   bool detail = debug_get_option_render_gpu_detail();
   if ((!debug_get_option_render_gpu_timing() && !detail) ||
       p_atomic_inc_return(&samples) > 512)
      return NULL;
   uint32_t bytes = detail ? align(32 + sizeof(struct rd_render_detail_header) +
      RD_RENDER_DETAIL_MAX_SLOTS * sizeof(struct rd_render_detail_slot), 4096) : 4096;
   struct fd_bo *bo = fd_bo_new(device->fd, bytes, 0, "radish-render-timing");
   uint64_t *map = bo ? fd_bo_map(bo) : NULL;
   if (!map) {
      if (bo)
         fd_bo_del(bo);
      return NULL;
   }
   map[0] = map[2] = UINT64_MAX;
   map[1] = UINT64_C(0x1964a5a55a5acafe);
   map[3] = UINT64_C(0xe69b5a5aa5a53501);
   map[4] = 0;
   if (detail) {
      struct rd_render_detail_header *header = (void *)((uint8_t *)map + 32);
      *header = (struct rd_render_detail_header) {
         .magic = RD_RENDER_DETAIL_MAGIC, .capacity = RD_RENDER_DETAIL_MAX_SLOTS,
         .format = format, .width = width, .height = height,
      };
      struct rd_render_detail_slot *slots = (void *)(header + 1);
      for (unsigned i = 0; i < header->capacity; i++)
         slots[i] = (struct rd_render_detail_slot) { .start = UINT64_MAX, .stop = UINT64_MAX };
   }
   __sync_synchronize();
   *start = os_time_get_nano();
   rd_render_timestamp_emit(ring, bo, 0);
   return bo;
}

uint32_t
rd_render_detail_begin(struct fd_ringbuffer *ring, struct fd_bo *bo,
                       enum rd_render_detail_phase phase, uint32_t draw)
{
   if (!bo || !debug_get_option_render_gpu_detail())
      return UINT32_MAX;
   uint8_t *map = fd_bo_map(bo);
   struct rd_render_detail_header *header = (void *)(map + 32);
   if (header->count >= header->capacity) {
      header->truncated++;
      return UINT32_MAX;
   }
   uint32_t index = header->count++;
   struct rd_render_detail_slot *slots = (void *)(header + 1);
   slots[index].phase = phase;
   slots[index].draw = draw;
   rd_render_timestamp_emit(ring, bo, 32 + sizeof(*header) + index * sizeof(*slots));
   return index;
}

void
rd_render_detail_end(struct fd_ringbuffer *ring, struct fd_bo *bo, uint32_t index)
{
   if (index != UINT32_MAX)
      rd_render_timestamp_emit(ring, bo, 32 + sizeof(struct rd_render_detail_header) +
         index * sizeof(struct rd_render_detail_slot) + sizeof(uint64_t));
}

VkResult
rd_execute_render_direct(struct rd_device *device, const struct rd_render *render,
                         struct rd_submit_window *window, const struct rd_render_batch *batch);


static VkResult
rd_execute_render_view(struct rd_device *device, const struct rd_render *render,
                       struct rd_submit_window *window)
{
   if (render->depth.view || render->stencil.view)
      return rd_execute_render_tiled_ds(device, render, window);
   bool gmem = rd_execute_render_gmem_supported(device, render);
   if (debug_get_option_render_gpu_timing() || debug_get_option_render_gpu_detail()) {
      unsigned inputs = 0, barriers = 0;
      util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
         inputs += rd_draw_uses_input_attachment(draw);
         barriers += draw->barrier;
      }
      fprintf(stderr, "RADISH_RENDER_SELECTION draws=%u format=%d inputs=%u barriers=%u samples=%u"
              " gmem=%u min_draws=%" PRId64 "\n",
              (unsigned)util_dynarray_num_elements(&render->draws, struct rd_draw),
              render->color_count && render->color[0].view ? render->color[0].view->vk.format : 0,
              inputs, barriers, (unsigned)render->samples, (unsigned)gmem, debug_get_option_gmem_min_draws());
      if (debug_get_option_render_gpu_detail()) {
         unsigned index = 0;
         util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
            const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
            fprintf(stderr, "RADISH_RENDER_DRAW_SHAPE index=%u clear=%u vertices=%u instances=%u"
                    " fs_instructions=%u fs_full_regs=%d fs_half_regs=%d textures=%u buffers=%u"
                    " blend=%u fs_double=%u viewport=%.0fx%.0f\n", index++,
                    draw->pipeline == device->clear_pipeline, draw->vertex_count, draw->instance_count,
                    gfx->fs.v->instrlen, gfx->fs.v->info.max_reg + 1, gfx->fs.v->info.max_half_reg + 1,
                    gfx->fs.res->resource_usage.texture_count, gfx->fs.res->buffer_count,
                    draw->cb.attachments[0].blend_enable, gfx->fs.v->info.double_threadsize,
                    draw->viewport.width, draw->viewport.height);
         }
      }
   }
   if (gmem)
      return rd_execute_render_gmem(device, render, window);
   return rd_execute_render_direct(device, render, window, NULL);
}

static void
rd_view_layer(struct rd_image_view *out, const struct rd_image_view *view, uint32_t layer)
{
   *out = *view;
   out->vk.base_array_layer += layer;
   out->vk.layer_count = 1;
}

/* Multiview: the render is replayed once per view in the mask, each time
 * on layer <view> of every attachment, with gl_ViewIndex = view. */
/* Layered rendering (layerCount > 1, no view mask): without geometry
 * shaders draws write layer 0, while clears (load-op and
 * vkCmdClearAttachments layer ranges) and resolves apply to their layers.
 * Layer 0 runs the whole render; each further layer runs on layer <L> of
 * every attachment with only the clears that cover it. */
static VkResult
rd_execute_render_layers(struct rd_device *device, const struct rd_render *render,
                         struct rd_submit_window *window)
{
   VkResult result = VK_SUCCESS;
   for (uint32_t layer = 0; layer < render->layers && result == VK_SUCCESS; layer++) {
      struct rd_render copy = *render;
      struct rd_image_view color[RD_MAX_RTS], resolve[RD_MAX_RTS], depth, stencil;
      for (unsigned i = 0; i < render->color_count; i++) {
         if (render->color[i].view) {
            rd_view_layer(&color[i], render->color[i].view, layer);
            copy.color[i].view = &color[i];
         }
         if (render->color[i].resolve) {
            rd_view_layer(&resolve[i], render->color[i].resolve, layer);
            copy.color[i].resolve = &resolve[i];
         }
      }
      if (render->depth.view) {
         rd_view_layer(&depth, render->depth.view, layer);
         copy.depth.view = &depth;
      }
      if (render->stencil.view) {
         if (render->stencil.view == render->depth.view) {
            copy.stencil.view = &depth;
         } else {
            rd_view_layer(&stencil, render->stencil.view, layer);
            copy.stencil.view = &stencil;
         }
      }
      copy.layers = 1;
      struct util_dynarray draws, queries;
      util_dynarray_init(&draws, NULL);
      util_dynarray_init(&queries, NULL);
      bool barrier = false;
      util_dynarray_foreach(&render->draws, struct rd_draw, d) {
         barrier |= d->barrier;
         bool keep = d->layer_count ? layer >= d->layer_first &&
                                       layer < d->layer_first + d->layer_count : layer == 0;
         if (keep) {
            struct rd_draw draw = *d;
            draw.barrier |= barrier;
            if (!rd_render_append_meta_draw(&draws, &draw)) {
               result = VK_ERROR_OUT_OF_HOST_MEMORY;
               break;
            }
            barrier = false;
         }
      }
       if (result == VK_SUCCESS && layer == 0) {
         const struct rd_draw *source = util_dynarray_begin(&render->draws);
         unsigned source_index = 0, kept_index = 0;
         util_dynarray_foreach(&render->queries, struct rd_render_query, q) {
            for (; source_index < q->draw_index; source_index++)
               if (!source[source_index].layer_count || !source[source_index].layer_first)
                  kept_index++;
            struct rd_render_query query = *q;
            query.draw_index = kept_index;
             if (!rd_render_append_query(&queries, &query)) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
                break;
             }
         }
      }
      copy.draws = draws;
      copy.queries = queries;
       if (result == VK_SUCCESS)
          result = rd_execute_render_view(device, &copy, window);
      util_dynarray_fini(&draws);
      util_dynarray_fini(&queries);
   }
   return result;
}

static VkResult
rd_execute_render_pass(struct rd_device *device, const struct rd_render *render,
                       struct rd_submit_window *window)
{
   if (!render->view_mask && render->layers > 1)
      return rd_execute_render_layers(device, render, window);
   if (!render->view_mask)
      return rd_execute_render_view(device, render, window);
   VkResult result = VK_SUCCESS;
   u_foreach_bit(view, render->view_mask) {
      struct rd_render copy = *render;
      struct rd_image_view color[RD_MAX_RTS], resolve[RD_MAX_RTS], depth, stencil;
      for (unsigned i = 0; i < render->color_count; i++) {
         if (render->color[i].view) {
            rd_view_layer(&color[i], render->color[i].view, view);
            copy.color[i].view = &color[i];
         }
         if (render->color[i].resolve) {
            rd_view_layer(&resolve[i], render->color[i].resolve, view);
            copy.color[i].resolve = &resolve[i];
         }
      }
      if (render->depth.view) {
         rd_view_layer(&depth, render->depth.view, view);
         copy.depth.view = &depth;
      }
      if (render->stencil.view) {
         if (render->stencil.view == render->depth.view) {
            copy.stencil.view = &depth;
         } else {
            rd_view_layer(&stencil, render->stencil.view, view);
            copy.stencil.view = &stencil;
         }
      }
      copy.view_mask = 0;
      copy.view_index = view;
      /* queries begin with the first view and end with the last; all views
       * count into the first of the view count's consecutive queries, the
       * others end up available and zero */
      bool first = view == (unsigned)ffs(render->view_mask) - 1;
      bool last = view == (unsigned)util_last_bit(render->view_mask) - 1;
      struct util_dynarray queries;
      util_dynarray_init(&queries, NULL);
      util_dynarray_foreach(&render->queries, struct rd_render_query, op) {
         if (op->end ? !last : !first)
            continue;
         for (unsigned i = 0; i < util_bitcount(render->view_mask); i++) {
            struct rd_render_query q = *op;
            q.query += i;
            q.zero |= i != 0;
            if (q.query < q.pool->vk.query_count && !rd_render_append_query(&queries, &q)) {
               result = VK_ERROR_OUT_OF_HOST_MEMORY;
               break;
            }
         }
         if (result != VK_SUCCESS)
            break;
      }
      copy.queries = queries;
      if (result == VK_SUCCESS)
         result = rd_execute_render_view(device, &copy, window);
      util_dynarray_fini(&queries);
      if (result != VK_SUCCESS)
         break;
   }
   return result;
}

/* A timestamp must be ordered with the draws on either side, including all
 * their layer/view replays. Finish the preceding draws, sample the GPU clock,
 * then continue with the stored attachments. Load-op clears are already draws. */
VkResult
rd_execute_render(struct rd_device *device, const struct rd_render *render,
                  struct rd_submit_window *window)
{
   if (!render->has_timestamp)
      return rd_execute_render_pass(device, render, window);

   const unsigned ndraws = util_dynarray_num_elements(&render->draws, struct rd_draw);
   const unsigned nqueries = util_dynarray_num_elements(&render->queries, struct rd_render_query);
   const struct rd_render_query *ops = util_dynarray_begin(&render->queries);
   unsigned first = 0;
   struct util_dynarray queries;
   util_dynarray_init(&queries, NULL);
   VkResult result = VK_SUCCESS;
   for (unsigned i = 0; i <= nqueries; i++) {
      const bool last = i == nqueries;
      unsigned end = last ? ndraws : ops[i].draw_index;
      if (!last && ops[i].pool->vk.query_type != VK_QUERY_TYPE_TIMESTAMP) {
         struct rd_render_query q = ops[i];
         q.draw_index -= first;
         if (!rd_render_append_query(&queries, &q)) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
         }
         continue;
      }

      struct rd_render part = *render;
      part.has_timestamp = false;
      if (end > first)
         part.draws.data = util_dynarray_element(&render->draws, struct rd_draw, first);
      part.draws.size = part.draws.capacity = (end - first) * sizeof(struct rd_draw);
      part.queries = queries;
      struct rd_render_attachment *atts[RD_MAX_RTS + 2] = { &part.depth, &part.stencil };
      for (unsigned j = 0; j < part.color_count; j++)
         atts[2 + j] = &part.color[j];
      for (unsigned j = 0; j < 2 + part.color_count; j++) {
         if (first && atts[j]->load != VK_ATTACHMENT_LOAD_OP_NONE_KHR)
            atts[j]->load = VK_ATTACHMENT_LOAD_OP_LOAD;
         if (!last) {
            if (atts[j]->store != VK_ATTACHMENT_STORE_OP_NONE_KHR)
               atts[j]->store = VK_ATTACHMENT_STORE_OP_STORE;
            atts[j]->resolve = NULL;
         }
      }
      if (last || part.draws.size || queries.size)
         result = rd_execute_render_pass(device, &part, NULL);
      if (result != VK_SUCCESS || last)
         break;

      struct rd_query_command stamp = {
         .pool = ops[i].pool, .first = ops[i].query,
         .count = render->view_mask ? util_bitcount(render->view_mask) : 1,
      };
      result = rd_execute_query(device, RD_CMD_QUERY_TIMESTAMP, &stamp);
      if (result != VK_SUCCESS)
         break;
      first = end;
      util_dynarray_clear(&queries);
   }
   util_dynarray_fini(&queries);
   return result;
}

VkResult
rd_execute_render_direct(struct rd_device *device, const struct rd_render *render,
                         struct rd_submit_window *window, const struct rd_render_batch *batch)
{
   uint32_t width = 0, height = 0;
   for (unsigned i = 0; i < render->color_count; i++) {
      const struct rd_render_attachment *a = &render->color[i];
      if (!a->view)
         continue;
      const struct rd_image *image = container_of(a->view->vk.image, struct rd_image, vk);
      if (!image->memory || image->vk.samples != render->samples)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      width = MAX2(width, a->view->vk.extent.width);
      height = MAX2(height, a->view->vk.extent.height);
   }
   const struct rd_image_view *views[] = {render->depth.view, render->stencil.view};
   for (unsigned i = 0; i < ARRAY_SIZE(views); i++) {
      const struct rd_image_view *view = views[i];
      if (!view)
         continue;
      const struct rd_image *image = container_of(view->vk.image, struct rd_image, vk);
      if (!image->memory || image->vk.samples != render->samples)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      width = MAX2(width, view->vk.extent.width);
      height = MAX2(height, view->vk.extent.height);
   }
   uint32_t samples = render->samples;
   if (!width) {
      /* a render without attachments rasterizes over its area, with the
       * pipelines' sample count */
      width = render->area.offset.x + render->area.extent.width;
      height = render->area.offset.y + render->area.extent.height;
      util_dynarray_foreach(&render->draws, struct rd_draw, d) {
         const struct vk_multisample_state *ms = d->pipeline->gfx->state.ms;
         if (ms)
            samples = MAX2(samples, ms->rasterization_samples);
      }
   }
   if (!width || !height || !util_dynarray_num_elements(&render->draws, struct rd_draw)) {
      util_dynarray_foreach(&render->queries, struct rd_render_query, op)
         rd_render_query_op(device, op);
      return width && height ? rd_render_resolves(device, render) : VK_SUCCESS;
   }
   struct fd_submit *submit;
   struct fd_ringbuffer *ring;
   if (batch) {
      submit = batch->submit;
      ring = batch->ring;
   } else {
      submit = fd_submit_new(device->pipe);
      if (!submit)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      ring = fd_submit_new_ringbuffer(submit, 0,
         FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
      if (!ring) {
         fd_submit_del(submit);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
   }
   uint32_t *initial_ring_start = ring->start;
   rd_gfx_restore(ring, device);
   rd_gfx_sysmem_prep(ring, device, render, width, height, samples);
   VkResult result = VK_SUCCESS;
   /* which draws need the sample counter: occlusion, or a statistics query
    * counting fragment-shader invocations active at that draw */
   unsigned ndraws = util_dynarray_num_elements(&render->draws, struct rd_draw);
   struct rd_gfx_program_cache program_cache = {0};
   bool queries = !batch && rd_render_needs_query_accounting(device, render);
   size_t nalloc = ndraws ? ndraws : 1;
   int *slots = queries ? calloc(nalloc, sizeof(int)) : NULL;
   bool *coverage = queries ? calloc(nalloc, sizeof(bool)) : NULL;
   struct rd_draw *resolved = queries ? calloc(nalloc, sizeof(struct rd_draw)) : NULL;
   if (queries && (!slots || !resolved || !coverage)) {
      free(slots);
      free(resolved);
      free(coverage);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   int fragments = 0;
   unsigned counted = 0;
   const struct rd_draw *previous = NULL;
   if (queries) {
      list_for_each_entry(struct rd_query_slot, slot, &device->active_queries, active_link)
         fragments += rd_stats_need_fragments(slot->pool);
      const struct rd_render_query *op = util_dynarray_begin(&render->queries);
      const struct rd_render_query *op_end = util_dynarray_end(&render->queries);
      for (unsigned i = 0; i < ndraws; i++) {
         for (; op < op_end && op->draw_index <= i; op++)
            if (rd_stats_need_fragments(op->pool))
               fragments += op->end ? -1 : 1;
         const struct rd_draw *d = util_dynarray_element(&render->draws, struct rd_draw, i);
         slots[i] = d->occlusion_pool || fragments > 0 ? (int)counted : -1;
         coverage[i] = fragments > 0 && !d->pipeline->gfx->fs.v->has_ssbo &&
                       !debug_get_option_no_coverage_pass();
         /* two counter pairs: the draw itself, and a coverage pass */
         counted += slots[i] >= 0 ? 2 : 0;
      }
   }
   struct fd_bo *counters = NULL;
   uint64_t *values = NULL;
   if (counted) {
      result = rd_create_sample_counters(device, counted, &counters, &values);
      if (result != VK_SUCCESS) {
         free(slots);
         free(resolved);
         free(coverage);
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
         return result;
      }
   }
   if (debug_get_option_render_query_debug())
      fprintf(stderr, "RADISH_RENDER_QUERY path=%s draws=%u counters=%u allocations=%u\n",
              queries ? "accounting" : "query-free", ndraws, counted, queries ? 3 : 0);
   int64_t timer_start = 0;
   struct fd_bo *timer_bo = batch ? NULL : rd_render_timer_prepare(device, ring, &timer_start,
      render->color_count && render->color[0].view ? render->color[0].view->vk.format : 0,
      width, height);
   bool native_render = rd_render_native_indirect_supported(device, render);
   for (unsigned i = 0; i < ndraws; i++) {
      const struct rd_draw *recorded = util_dynarray_element(&render->draws, struct rd_draw, i);
      const struct rd_draw *draw = recorded;
      struct rd_draw indirect;
      bool native = native_render && draw->indirect;
      if (draw->indirect && debug_get_option_draw_indirect_debug())
         fprintf(stderr, "RADISH_DRAW_INDIRECT path=%s\n", native ? "native" : "cpu");
      if (draw->indirect && !native) {
         indirect = *draw;
         result = rd_resolve_draw_indirect(device, &indirect);
         if (result != VK_SUCCESS)
            break;
         draw = &indirect;
      }
      if (draw->barrier) {
         /* make the colour writes so far visible to texture fetches */
         rd_event(ring, device, PC_CCU_FLUSH_COLOR_TS, true);
         rd_event(ring, device, PC_CCU_FLUSH_DEPTH_TS, true);
         rd_event(ring, device, CACHE_FLUSH_TS, true);
         OUT_WFI5(ring);
         OUT_PKT4(ring, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
         for (unsigned j = 0; j < 4; j++)
            OUT_RING(ring, 0);
         OUT_RING(ring, 0x00000012);
         OUT_WFI5(ring);
      }
      if (!native && (!draw->vertex_count || !draw->instance_count))
         continue;
      if (draw->indexed && (!draw->index_buffer || !draw->index_buffer->memory ||
                            !draw->index_buffer->memory->bo)) {
         result = VK_ERROR_UNKNOWN;
         break;
      }
      if (queries)
         resolved[i] = *draw;
      fd_ringbuffer_attach_bo(ring, draw->pipeline->gfx->vs.bo);
      fd_ringbuffer_attach_bo(ring, draw->pipeline->gfx->fs.bo);
      if (queries && coverage[i]) {
         /* fragment-shader invocations: count the rasterized samples of the
          * draw with depth/stencil tests off and nothing written (the shader
          * has no side effects), before the draw itself */
         struct rd_draw pass = *draw;
         memset(&pass.ds, 0, sizeof(pass.ds));
         for (unsigned j = 0; j < ARRAY_SIZE(pass.cb.attachments); j++)
            pass.cb.attachments[j].write_mask = 0;
         rd_sample_count(ring, device, counters, ((slots[i] + 1) * 2) * 16);
          rd_gfx_draw(ring, device, render, &pass, &program_cache, true, UINT32_MAX, false);
         rd_sample_count(ring, device, counters, ((slots[i] + 1) * 2 + 1) * 16);
      }
      if (queries && slots[i] >= 0)
         rd_sample_count(ring, device, counters, (slots[i] * 2) * 16);
      bool emit_vp = !previous ||
         memcmp(&previous->viewport, &draw->viewport, sizeof(draw->viewport));
      if (!emit_vp && rd_gmem_draw_needs_idle(previous, draw))
         OUT_WFI5(ring);
      uint32_t detail = rd_render_detail_begin(ring, timer_bo,
         draw->pipeline == device->clear_pipeline ? RD_RENDER_DETAIL_CLEAR : RD_RENDER_DETAIL_DRAW, i);
       previous = rd_gfx_draw(ring, device, render, draw, &program_cache, emit_vp, UINT32_MAX, false) ?
         recorded : NULL;
      if (vk_device_is_lost(&device->vk)) {
         result = VK_ERROR_DEVICE_LOST;
         break;
      }
      rd_render_detail_end(ring, timer_bo, detail);
      if (queries && slots[i] >= 0)
         rd_sample_count(ring, device, counters, (slots[i] * 2 + 1) * 16);
   }
   if (result != VK_SUCCESS) {
      if (counters)
         fd_bo_del(counters);
      if (timer_bo)
         fd_bo_del(timer_bo);
      free(slots);
      free(resolved);
      free(coverage);
      if (!batch) {
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
      }
      return result;
   }
   OUT_PKT7(ring, CP_SKIP_IB2_ENABLE_GLOBAL, 1);
   OUT_RING(ring, 0);
   rd_event(ring, device, PC_CCU_FLUSH_COLOR_TS, true);
   rd_event(ring, device, PC_CCU_FLUSH_DEPTH_TS, true);
   rd_flush(device, ring);
   if (timer_bo)
      rd_render_timestamp_emit(ring, timer_bo, 16);
   rd_submit_classify_render(device, submit, render, counters);
   if (timer_bo && debug_get_option_readonly_bo_tracking() &&
       fd_device_version(device->fd) >= FD_VERSION_SOFTPIN)
      fd_submit_set_bo_access(submit, timer_bo, FD_RELOC_FLAGS_INIT);
   if (batch)
      return VK_SUCCESS;
   device->render_timing_bo = timer_bo;
   device->render_timing_start_ns = timer_start;
   device->render_timing_gmem = false;
   result = queries ?
      rd_finish_submit(device, submit, ring, NULL, NULL) :
      rd_finish_window_submit(device, submit, ring, window, initial_ring_start, true);
   device->render_timing_bo = NULL;
   if (timer_bo) {
      if (!window || queries)
         rd_render_timing_report(device, timer_bo, timer_start, false, result);
      fd_bo_del(timer_bo);
   }
   if (result == VK_SUCCESS && queries) {
      const struct rd_render_query *op = util_dynarray_begin(&render->queries);
      const struct rd_render_query *op_end = util_dynarray_end(&render->queries);
      for (unsigned i = 0; i < ndraws; i++) {
         for (; op < op_end && op->draw_index <= i; op++)
            rd_render_query_op(device, op);
         if (!resolved[i].vertex_count || !resolved[i].instance_count)
            continue;
         uint64_t samples = slots[i] >= 0 ?
            values[(slots[i] * 2 + 1) * 2] - values[(slots[i] * 2) * 2] : 0;
         uint64_t fragments = coverage[i] ?
            values[((slots[i] + 1) * 2 + 1) * 2] - values[((slots[i] + 1) * 2) * 2] : samples;
         if (debug_get_option_debug_queries())
            fprintf(stderr, "radish: draw %u vertices %u instances %u samples %" PRIu64
                    " fragments %" PRIu64 " raw %" PRIx64 " %" PRIx64 " %" PRIx64 " %" PRIx64 "\n",
                    i, resolved[i].vertex_count,
                    resolved[i].instance_count, samples, fragments,
                    slots[i] >= 0 ? values[slots[i] * 4] : 0, slots[i] >= 0 ? values[slots[i] * 4 + 1] : 0,
                    slots[i] >= 0 ? values[slots[i] * 4 + 2] : 0, slots[i] >= 0 ? values[slots[i] * 4 + 3] : 0);
         result = rd_account_draw(device, &resolved[i], samples, fragments);
         if (result != VK_SUCCESS)
            break;
       }
      if (result == VK_SUCCESS)
         for (; op < op_end; op++)
            rd_render_query_op(device, op);
   }
   if (counters)
      fd_bo_del(counters);
   free(slots);
   free(resolved);
   free(coverage);
   if (result != VK_SUCCESS)
      return result;
   return rd_render_resolves(device, render);
}

bool
rd_render_native_indirect_supported(struct rd_device *device, const struct rd_render *render)
{
   if (device->trace || render->layers != 1 || render->view_mask || render->depth.view ||
       render->stencil.view || render->color_count != 1 || !render->color[0].view ||
       render->color[0].resolve || render->samples != VK_SAMPLE_COUNT_1_BIT ||
       rd_render_needs_query_accounting(device, render))
      return false;
   util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
      if (draw->indirect && !rd_native_draw_supported(draw))
         return false;
   }
   return true;
}

/* The queue already excludes layering, depth/stencil and resolves via
 * rd_render_exports_fence. The remaining work must be entirely GPU-side. */
bool
rd_render_batch_supported(struct rd_device *device, const struct rd_render *render)
{
   unsigned draws = util_dynarray_num_elements(&render->draws, struct rd_draw);
   if (!draws || draws > 16 || render->samples != VK_SAMPLE_COUNT_1_BIT ||
       render->color_count != 1 || !render->color[0].view ||
       debug_get_option_render_gpu_timing() || debug_get_option_render_gpu_detail() ||
       rd_execute_render_gmem_supported(device, render) ||
       rd_render_needs_query_accounting(device, render))
      return false;
   util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
      if (draw->indirect && !rd_native_draw_supported(draw))
         return false;
   }
   return true;
}

VkResult
rd_execute_render_batch(struct rd_device *device, const struct rd_command *commands,
                        unsigned count, struct rd_submit_window *window)
{
   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   const struct rd_render_batch batch = { submit, ring };
   uint32_t *initial_ring_start = ring->start;
   for (unsigned i = 0; i < count; i++) {
      if (commands[i].type == RD_CMD_BARRIER) {
         /* Each pass still ends in a CCU flush + cache wait and the next
          * starts with an invalidate, including for input attachments. */
         __sync_synchronize();
         continue;
      }
      assert(commands[i].type == RD_CMD_RENDER);
      VkResult result = rd_execute_render_direct(device, commands[i].render, NULL, &batch);
      if (result != VK_SUCCESS) {
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
         return result;
      }
   }
   return rd_finish_window_submit(device, submit, ring, window, initial_ring_start, true);
}

