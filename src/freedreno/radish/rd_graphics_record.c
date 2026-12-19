#include "rd_graphics_internal.h"
#include "rd_graphics_helpers.h"

/* --- recording ------------------------------------------------------------ */

struct rd_descriptor_block {
   struct rd_descriptor_block *next;
   uint32_t used, capacity;
   struct rd_descriptor descriptors[];
};

static struct rd_descriptor *
rd_render_alloc_descriptors(struct rd_command_buffer *command, struct rd_render *render,
                            uint32_t count)
{
   if (!count || count > RD_MAX_ACTIVE_RESOURCES) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return NULL;
   }
   if (!render->descriptor_arena) {
      struct rd_descriptor *copy = vk_alloc(&command->vk.pool->alloc, count * sizeof(*copy), 8,
                                            VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (!copy)
         rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return copy;
   }
   struct rd_descriptor_block *block = render->descriptor_blocks;
   if (!block || count > block->capacity - block->used) {
      uint32_t capacity = MAX2(count, block ? MIN2(block->capacity * 2, 128) : 16);
      struct rd_descriptor_block *next = vk_alloc(&command->vk.pool->alloc,
         sizeof(*next) + capacity * sizeof(next->descriptors[0]), 8,
         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (!next) {
         rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }
      next->next = block;
      next->used = 0;
      next->capacity = capacity;
      render->descriptor_blocks = block = next;
   }
   struct rd_descriptor *copy = block->descriptors + block->used;
   block->used += count;
   return copy;
}

static void
rd_render_free_descriptors(struct rd_command_buffer *command, struct rd_render *render,
                           struct rd_descriptor *descriptors)
{
   if (!render->descriptor_arena)
      vk_free(&command->vk.pool->alloc, descriptors);
}

void
rd_render_free(struct rd_command_buffer *command, struct rd_render *render)
{
   if (!render)
      return;
   if (render->descriptor_arena) {
      struct rd_descriptor_block *block = render->descriptor_blocks;
      while (block) {
         struct rd_descriptor_block *next = block->next;
         vk_free(&command->vk.pool->alloc, block);
         block = next;
      }
   } else {
      util_dynarray_foreach(&render->draws, struct rd_draw, draw) {
         vk_free(&command->vk.pool->alloc, draw->descriptors[0]);
         vk_free(&command->vk.pool->alloc, draw->descriptors[1]);
      }
   }
   util_dynarray_fini(&render->draws);
   util_dynarray_fini(&render->queries);
   vk_free(&command->vk.pool->alloc, render);
}

bool
rd_area_fits(VkRect2D area, uint32_t width, uint32_t height)
{
   return area.offset.x >= 0 && area.offset.y >= 0 && area.extent.width && area.extent.height &&
          (uint64_t)area.offset.x + area.extent.width <= width &&
          (uint64_t)area.offset.y + area.extent.height <= height;
}

static bool
rd_render_view_fits(const struct vk_image_view *view, VkRect2D area, uint32_t layers)
{
   return layers <= view->layer_count && rd_area_fits(area, view->extent.width, view->extent.height);
}

/* Common lowering synthesizes LOAD/STORE for intermediate subpasses, including
 * overlapping multiview masks. Do not change those enums: earlier draw values
 * must survive. Instead keep the original NONE policy and use sysmem for the
 * entire legacy pass. Sysmem has no explicit attachment load, store or discard.
 * Inspect descriptions by attachment index, not by image view (aliases may have
 * different ops). Unused descriptions have no load/store operations. */
bool
rd_render_pass_none(struct rd_render *render, const struct vk_render_pass *pass,
                    uint32_t subpass_idx)
{
   if (!pass)
      return true;
   for (unsigned i = 0; i < pass->attachment_count; i++) {
      const struct vk_render_pass_attachment *a = &pass->attachments[i];
      if (!a->view_mask)
         continue;
      bool main_none = (a->aspects & (VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT)) &&
         (a->load_op == VK_ATTACHMENT_LOAD_OP_NONE_KHR ||
          a->store_op == VK_ATTACHMENT_STORE_OP_NONE_KHR);
      bool stencil_none = (a->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) &&
         (a->stencil_load_op == VK_ATTACHMENT_LOAD_OP_NONE_KHR ||
          a->stencil_store_op == VK_ATTACHMENT_STORE_OP_NONE_KHR);
      /* Also reject input-only DS NONE, which may never reach the ordinary
       * attachment validator, or may have its NONE hidden by lowering. */
      if ((main_none || stencil_none) &&
          (a->aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
         return false;
      render->sysmem_none |= main_none;
   }
   const struct vk_subpass *subpass = &pass->subpasses[subpass_idx];
   for (unsigned i = 0; i < MIN2(render->color_count, subpass->color_count); i++) {
      uint32_t index = subpass->color_attachments[i].attachment;
      if (index == VK_ATTACHMENT_UNUSED || !render->color[i].view)
         continue;
      const struct vk_render_pass_attachment *a = &pass->attachments[index];
      render->color[i].load_none = a->load_op == VK_ATTACHMENT_LOAD_OP_NONE_KHR;
      render->color[i].store_none = a->store_op == VK_ATTACHMENT_STORE_OP_NONE_KHR;
   }
   return true;
}

bool
rd_render_attachment(struct rd_render_attachment *out, const VkRenderingAttachmentInfo *info,
                     VkRect2D area, uint32_t layers)
{
   if (!info || !info->imageView)
      return true;
   out->view = rd_image_view_from_handle(info->imageView);
   if (!rd_attachment_ops_supported(info->loadOp, info->storeOp,
                                    vk_format_has_depth(out->view->vk.format) ||
                                    vk_format_has_stencil(out->view->vk.format)))
      return false;
   if (!rd_render_view_fits(&out->view->vk, area, layers))
      return false;
   if (info->resolveMode != VK_RESOLVE_MODE_NONE) {
      out->resolve = rd_image_view_from_handle(info->resolveImageView);
      if (!out->resolve || !rd_render_view_fits(&out->resolve->vk, area, layers) ||
          out->view->vk.image->samples != VK_SAMPLE_COUNT_4_BIT ||
          out->resolve->vk.image->samples != VK_SAMPLE_COUNT_1_BIT ||
          out->view->vk.format != out->resolve->vk.format)
         return false;
      out->resolve_mode = info->resolveMode;
   }
   out->load = info->loadOp;
   out->store = info->storeOp;
   out->clear = info->clearValue;
   out->load_none = info->loadOp == VK_ATTACHMENT_LOAD_OP_NONE_KHR;
   out->store_none = info->storeOp == VK_ATTACHMENT_STORE_OP_NONE_KHR;
   return true;
}

bool
rd_local_read_format_pair_valid(VkFormat producer, VkFormat consumer, bool prototype)
{
   /* The input descriptor is still emitted as FP16 RGBA. Only broaden the
    * output: rd_format.c maps both UNORM targets to R8G8B8A8_UNORM, with
    * their channel order handled by rd_gmem_emit_mrt's COLOR_SWAP. Both
    * use the existing four-byte GMEM allocation and resolve path. */
   return producer == VK_FORMAT_R16G16B16A16_SFLOAT &&
      (consumer == VK_FORMAT_B8G8R8A8_UNORM ||
       (prototype && consumer == VK_FORMAT_R8G8B8A8_UNORM));
}

bool
rd_local_read_draw_count_valid(unsigned producer, unsigned consumer, bool prototype)
{
   /* Replay the entire producer IB, not independently culled draw segments:
    * later draws may depend on cached program state from earlier draws.
    * Keep a bounded stack allocation and the legacy limit when disabled. */
   return producer && producer <= (prototype ? 64 : 16) && consumer == 1;
}

void
rd_gmem_tag_subpass(struct rd_render *render, const struct vk_command_buffer *cmd)
{
   const struct vk_render_pass *pass = cmd->render_pass;
   if (!pass || pass->is_multiview || pass->subpass_count != 2 || pass->attachment_count != 2 ||
       cmd->subpass_idx > 1 || render->color_count != 1 || !render->color[0].view)
      return;

   const struct vk_subpass *src = &pass->subpasses[0], *dst = &pass->subpasses[1];
   if (src->color_count != 1 || src->input_count || dst->color_count != 1 || dst->input_count != 1)
      return;
   uint32_t a = src->color_attachments[0].attachment;
   uint32_t b = dst->color_attachments[0].attachment;
   if (a >= 2 || b >= 2 || a == b || dst->input_attachments[0].attachment != a ||
        !rd_local_read_format_pair_valid(pass->attachments[a].format,
                                        pass->attachments[b].format,
                                        debug_get_option_local_read_prototype()) ||
       &render->color[0].view->vk != cmd->attachments[cmd->subpass_idx ? b : a].image_view)
      return;

   /* Only a framebuffer-local edge can be reordered across tiles. */
   bool local = false;
   for (unsigned i = 0; i < pass->dependency_count; i++) {
      const struct vk_subpass_dependency *dep = &pass->dependencies[i];
      if ((dep->src_subpass == VK_SUBPASS_EXTERNAL && dep->dst_subpass == 0) ||
          (dep->src_subpass == 1 && dep->dst_subpass == VK_SUBPASS_EXTERNAL))
         continue;
      if (dep->src_subpass != 0 || dep->dst_subpass != 1 ||
          dep->flags != VK_DEPENDENCY_BY_REGION_BIT ||
          dep->src_stage_mask != VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT ||
          dep->dst_stage_mask != VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT ||
          (dep->src_access_mask & ~VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) ||
          (dep->dst_access_mask & ~(VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT)))
         return;
      local |= (dep->src_access_mask & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) && dep->dst_access_mask;
   }
   if (!local)
      return;
   render->gmem_subpass_role = cmd->subpass_idx ? RD_GMEM_SUBPASS_CONSUMER : RD_GMEM_SUBPASS_PRODUCER;
   render->gmem_discard = !cmd->subpass_idx &&
      pass->attachments[a].store_op == VK_ATTACHMENT_STORE_OP_DONT_CARE;
}

bool
rd_local_read_pattern_valid(VkImageLayout producer, VkImageLayout input,
                            VkImageLayout consumer, uint32_t input_index,
                            uint32_t output_location)
{
   /* Only the existing distinct-image, pixel-local render-pass pattern.
    * GENERAL is legal for both roles; no same-draw feedback is implied. */
   return (producer == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || producer == VK_IMAGE_LAYOUT_GENERAL) &&
          (input == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || input == VK_IMAGE_LAYOUT_GENERAL) &&
          (consumer == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || consumer == VK_IMAGE_LAYOUT_GENERAL) &&
          input_index == 0 && output_location == 0;
}

static void
rd_draw_descriptor_cache_track_set(struct rd_draw_descriptor_cache *cache, unsigned index,
                                   const struct rd_descriptor_set *set)
{
   const uint32_t bit = 1u << index;
   if (!(cache->set_mask & bit)) {
      cache->set_mask |= bit;
      cache->set_versions[index] = set->version;
   }
}

static bool
rd_copy_stage_descriptors(struct rd_command_buffer *command, struct rd_render *render,
                          const struct rd_pipeline *stage, unsigned stage_index,
                          struct rd_draw_descriptor_cache *cache, struct rd_descriptor **out)
{
   *out = NULL;
   struct rd_stage_dynamic_offsets *offsets = cache ? &cache->offsets[stage_index] : NULL;
   if (offsets)
      offsets->count = 0;
   if (!stage->resource_count)
      return true;
   struct rd_descriptor *copy = rd_render_alloc_descriptors(command, render, stage->resource_count);
   if (!copy)
      return false;
   memset(copy, 0, stage->resource_count * sizeof(*copy));
   const struct rd_bind_state *bound = &command->bind[1];
   const struct rd_pipeline_layout *layout = container_of(stage->layout, const struct rd_pipeline_layout, vk);
   uint8_t compatibility[RD_MAX_SETS][BLAKE3_OUT_LEN];
   bool compatibility_ready = false;
   for (uint32_t i = 0; i < stage->resource_count; i++) {
      if (!((stage->used_descriptors | stage->resource_usage.descriptors) & (UINT64_C(1) << i)))
         continue;
      const struct rd_nir_resource_binding *resource = &stage->resources[i];
      uint32_t index = resource->descriptor_set;
      const struct rd_descriptor_set *set = index < RD_MAX_SETS ? bound->sets[index] : NULL;
      bool compatible = set && resource->logical_slot < set->layout->descriptor_count &&
                        resource->logical_slot < RD_MAX_BINDINGS;
      if (compatible && (layout->gtk_ycbcr_compat || bound->gtk_ycbcr_tagged[index])) {
         compatible = index < stage->layout->set_count && stage->layout->set_layouts[index] &&
            !memcmp(set->layout->vk.blake3, stage->layout->set_layouts[index]->blake3, BLAKE3_OUT_LEN);
         bool relaxed = layout->gtk_ycbcr_compat && bound->gtk_ycbcr_tagged[index] &&
            !memcmp(bound->gtk_ycbcr_family[index], layout->gtk_ycbcr_family, BLAKE3_OUT_LEN);
         if (compatible && !relaxed) {
            if (!compatibility_ready) {
               rd_layout_compatibility(stage->layout, compatibility);
               compatibility_ready = true;
            }
            compatible = !memcmp(bound->set_compatibility[index][index], compatibility[index], BLAKE3_OUT_LEN);
         }
      }
      if (!compatible) {
         if (debug_get_bool_option("RADISH_RESOURCE_DIAGNOSTICS", false))
            fprintf(stderr, "radish: missing graphics descriptor stage=%u set=%u binding=%u element=%u resource=%u count=%u\n",
                    stage->variant->type, resource->descriptor_set, resource->binding,
                    resource->array_element, i, stage->resource_count);
         rd_render_free_descriptors(command, render, copy);
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return false;
      }
      if (cache)
         rd_draw_descriptor_cache_track_set(cache, index, set);
      copy[i] = set->descriptors[resource->logical_slot];
      if (copy[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
          copy[i].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
         uint32_t offset = bound->dynamic_offsets[index][resource->logical_slot];
         if (!rd_descriptor_apply_dynamic_offset(&copy[i], offset)) {
            rd_render_free_descriptors(command, render, copy);
            rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
            return false;
         }
         if (offsets) {
            offsets->entries[offsets->count++] = (struct rd_stage_dynamic_offset) {
               .set = index, .slot = resource->logical_slot, .value = offset,
            };
         }
      }
      if (!rd_descriptor_ready(&copy[i], true)) {
         rd_render_free_descriptors(command, render, copy);
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return false;
      }
   }
   *out = copy;
   return true;
}

struct rd_render *
rd_render_new(struct rd_command_buffer *command)
{
   struct rd_render *render = vk_zalloc(&command->vk.pool->alloc, sizeof(*render), 8,
                                        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!render) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   util_dynarray_init(&render->draws, NULL);
   util_dynarray_init(&render->queries, NULL);
   render->descriptor_arena = debug_get_option_descriptor_arena();
   struct rd_command *recorded = rd_command_append(command, RD_CMD_RENDER);
   if (!recorded) {
      rd_render_free(command, render);
      return NULL;
   }
   recorded->render = render;
   return render;
}

void
rd_render_barrier(struct rd_command_buffer *command)
{
   if (!command->render && command->render_continue) {
      command->render = rd_render_new(command);
      if (!command->render)
         return;
      command->render->continued = true;
   }
   if (command->render)
      command->render->trailing_barrier = true;
}

bool
rd_draw_uses_input_attachment(const struct rd_draw *draw)
{
   const struct rd_pipeline *stage = draw->pipeline->gfx->fs.res;
   for (uint32_t i = 0; i < stage->resource_count; i++)
      if ((stage->resource_usage.descriptors & (UINT64_C(1) << i)) &&
          stage->resources[i].type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
         return true;
   return false;
}

struct rd_draw *
rd_render_append_draw(struct rd_command_buffer *command, struct rd_render *render,
                      const struct rd_draw *draw)
{
   bool input = render->load_clear_pending && rd_draw_uses_input_attachment(draw);
   struct rd_draw *copy = util_dynarray_grow(&render->draws, struct rd_draw, 1);
   if (!copy) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   memcpy(copy, draw, sizeof(*copy));
   copy->barrier |= render->trailing_barrier || input;
   render->trailing_barrier = false;
   if (input)
      render->load_clear_pending = false;
   return copy;
}

static bool
rd_clone_descriptors(struct rd_command_buffer *command, struct rd_render *render,
                     const struct rd_descriptor *src, uint32_t count,
                     struct rd_descriptor **out)
{
   *out = NULL;
   if (!src || !count)
      return true;
   struct rd_descriptor *copy = rd_render_alloc_descriptors(command, render, count);
   if (!copy)
      return false;
   memcpy(copy, src, count * sizeof(*copy));
   *out = copy;
   return true;
}

bool
rd_render_append_query(struct util_dynarray *queries, const struct rd_render_query *query)
{
   struct rd_render_query *copy = util_dynarray_grow(queries, struct rd_render_query, 1);
   if (!copy)
      return false;
   *copy = *query;
   return true;
}

bool
rd_render_append_meta_draw(struct util_dynarray *draws, const struct rd_draw *draw)
{
   struct rd_draw *copy = util_dynarray_grow(draws, struct rd_draw, 1);
   if (!copy)
      return false;
   *copy = *draw;
   return true;
}

bool
rd_clear_rect_fits(const struct rd_render *render, VkRect2D rect, uint32_t first, uint32_t count)
{
   return count && first < render->layers && count <= render->layers - first &&
          rect.offset.x >= render->area.offset.x && rect.offset.y >= render->area.offset.y &&
          rd_area_fits(rect, render->area.offset.x + render->area.extent.width,
                       render->area.offset.y + render->area.extent.height);
}

bool
rd_render_execute(struct rd_command_buffer *primary, const struct rd_render *src)
{
   struct rd_render *dst = primary->render;
   if (!src->continued) {
      dst = rd_render_new(primary);
      if (!dst)
         return false;
      struct util_dynarray draws = dst->draws, queries = dst->queries;
      struct rd_descriptor_block *blocks = dst->descriptor_blocks;
      bool arena = dst->descriptor_arena;
      *dst = *src;
      dst->draws = draws;
      dst->queries = queries;
      dst->descriptor_blocks = blocks;
      dst->descriptor_arena = arena;
      dst->trailing_barrier = false;
      dst->load_clear_pending = false;
   } else if (!dst) {
      rd_set_error(&primary->vk, VK_ERROR_UNKNOWN);
      return false;
   }
   util_dynarray_foreach(&src->draws, struct rd_draw, draw) {
      /* The render area and framebuffer layer count are not inherited by a
       * secondary; check its clear rectangles once the framebuffer is known. */
      if (src->continued && draw->layer_count &&
          !rd_clear_rect_fits(dst, draw->scissor, draw->layer_first, draw->layer_count)) {
         rd_set_error(&primary->vk, VK_ERROR_UNKNOWN);
         return false;
      }
      struct rd_draw copy = *draw;
      if (!rd_clone_descriptors(primary, dst, draw->descriptors[0],
             draw->pipeline->gfx->vs.res->resource_count, &copy.descriptors[0]) ||
          !rd_clone_descriptors(primary, dst, draw->descriptors[1],
             draw->pipeline->gfx->fs.res->resource_count, &copy.descriptors[1])) {
         rd_render_free_descriptors(primary, dst, copy.descriptors[0]);
         return false;
      }
      if (!rd_render_append_draw(primary, dst, &copy)) {
         rd_render_free_descriptors(primary, dst, copy.descriptors[0]);
         rd_render_free_descriptors(primary, dst, copy.descriptors[1]);
         return false;
      }
   }
   unsigned base = util_dynarray_num_elements(&dst->draws, struct rd_draw) -
                   util_dynarray_num_elements(&src->draws, struct rd_draw);
   util_dynarray_foreach(&src->queries, struct rd_render_query, query) {
      struct rd_render_query copy = *query;
      copy.draw_index += base;
      if (!rd_render_append_query(&dst->queries, &copy)) {
         rd_set_error(&primary->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
   }
   dst->trailing_barrier |= src->trailing_barrier;
   dst->load_clear_pending |= src->load_clear_pending;
   dst->has_timestamp |= src->has_timestamp;
   return true;
}

/* Occlusion query begin/end recorded inside a render pass: kept with the
 * render, so the slot is reset before its draws run and made available
 * after. Returns false outside a render. */
bool
rd_render_query(struct rd_command_buffer *command, struct rd_query_pool *pool,
                uint32_t query, bool end)
{
   if (!command->render && command->render_continue) {
      command->render = rd_render_new(command);
      if (!command->render)
         return true;
      command->render->continued = true;
   }
   if (!command->render)
      return false;
   command->render->has_timestamp |= pool->vk.query_type == VK_QUERY_TYPE_TIMESTAMP;
   struct rd_render_query op = {
      .pool = pool, .query = query, .end = end,
      .draw_index = util_dynarray_num_elements(&command->render->draws, struct rd_draw),
   };
   if (!rd_render_append_query(&command->render->queries, &op))
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
   return true;
}

static bool
rd_draw_descriptor_cache_enabled(const struct rd_command_buffer *command, bool ordinary)
{
   /* Successful snapshots reference immutable views and already-bound
    * non-sparse resources. Only share the snapshot memory in its own arena. */
   return ordinary && command->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY &&
          command->render && command->render->descriptor_arena &&
          debug_get_option_draw_descriptor_cache();
}

static bool
rd_draw_descriptor_cache_hit(const struct rd_command_buffer *command)
{
   const struct rd_draw_descriptor_cache *cache = &command->draw_descriptor_cache;
   if (!cache->render || cache->render != command->render ||
       cache->pipeline != command->gfx_pipeline ||
       cache->bind_generation != command->gfx_descriptor_bind_generation ||
       cache->draws_size != command->render->draws.size)
      return false;

   const struct rd_bind_state *bound = &command->bind[1];
   /* As for a fresh snapshot, referenced bindings must be live: freeing one
    * (including by pool reset) invalidates any command buffer using it. */
   for (unsigned i = 0; i < RD_MAX_SETS; i++) {
      if (!(cache->set_mask & (1u << i)))
         continue;
      const struct rd_descriptor_set *set = bound->sets[i];
      if (!set || set->version.serial != cache->set_versions[i].serial ||
          set->version.generation != cache->set_versions[i].generation)
         return false;
   }
   for (unsigned s = 0; s < 2; s++) {
      const struct rd_stage_dynamic_offsets *offsets = &cache->offsets[s];
      for (unsigned i = 0; i < offsets->count; i++) {
         const struct rd_stage_dynamic_offset *entry = &offsets->entries[i];
         if (entry->value != bound->dynamic_offsets[entry->set][entry->slot])
            return false;
      }
   }
   return true;
}

struct rd_draw *
rd_record_draw(struct rd_command_buffer *command, bool ordinary)
{
   struct rd_pipeline *pipeline = command->gfx_pipeline;
   if (!command->render && command->render_continue) {
      command->render = rd_render_new(command);
      if (!command->render)
         return NULL;
      command->render->continued = true;
   }
   if (!command->render || !pipeline || !pipeline->gfx) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return NULL;
   }
   const struct vk_dynamic_graphics_state *dyn = &command->vk.dynamic_graphics_state;
   struct rd_draw draw = {
      .pipeline = pipeline,
      .viewport = dyn->vp.viewports[0],
      .scissor = dyn->vp.scissors[0],
      .cull = dyn->rs.cull_mode,
      .front = dyn->rs.front_face,
      .polygon_mode = dyn->rs.polygon_mode,
      .ds = dyn->ds,
      .cb = dyn->cb,
      .bias_enable = dyn->rs.depth_bias.enable,
      .bias_constant = dyn->rs.depth_bias.constant_factor,
      .bias_clamp = dyn->rs.depth_bias.clamp,
      .bias_slope = dyn->rs.depth_bias.slope_factor,
      .line_width = dyn->rs.line.width,
      .sample_mask = dyn->ms.sample_mask,
      .alpha_to_coverage = dyn->ms.alpha_to_coverage_enable,
      .rasterizer_discard = dyn->rs.rasterizer_discard_enable,
      .index_buffer = command->index_buffer,
      .index_offset = command->index_offset,
      .index_type = command->index_type,
      .occlusion_pool = command->occlusion_pool,
      .occlusion_query = command->occlusion_query,
   };
   memcpy(draw.vertex_buffers, command->vertex_buffers, sizeof(draw.vertex_buffers));
   memcpy(draw.vertex_offsets, command->vertex_offsets, sizeof(draw.vertex_offsets));
   memcpy(draw.vertex_sizes, command->vertex_sizes, sizeof(draw.vertex_sizes));
   memcpy(draw.push, command->gfx_push, sizeof(draw.push));
   struct rd_render *render = command->render;
   struct rd_draw_descriptor_cache *cache = rd_draw_descriptor_cache_enabled(command, ordinary) ?
      &command->draw_descriptor_cache : NULL;
   const bool cache_hit = cache && rd_draw_descriptor_cache_hit(command);
   if (cache_hit) {
      memcpy(draw.descriptors, cache->descriptors, sizeof(draw.descriptors));
   } else {
      if (cache)
         rd_invalidate_draw_descriptor_cache(command);
      if (!rd_copy_stage_descriptors(command, render, pipeline->gfx->vs.res, 0,
                                     cache, &draw.descriptors[0]) ||
          !rd_copy_stage_descriptors(command, render, pipeline->gfx->fs.res, 1,
                                     cache, &draw.descriptors[1])) {
         rd_render_free_descriptors(command, render, draw.descriptors[0]);
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return NULL;
      }
   }
   struct rd_draw *recorded = rd_render_append_draw(command, render, &draw);
   if (!recorded) {
      rd_render_free_descriptors(command, render, draw.descriptors[0]);
      rd_render_free_descriptors(command, render, draw.descriptors[1]);
   } else if (cache) {
      if (!cache_hit) {
         cache->render = render;
         cache->pipeline = pipeline;
         cache->bind_generation = command->gfx_descriptor_bind_generation;
         memcpy(cache->descriptors, draw.descriptors, sizeof(cache->descriptors));
      }
      cache->draws_size = render->draws.size;
   }
   return recorded;
}

bool
rd_multi_draw_args_valid(uint32_t count, uint32_t stride, size_t element_size)
{
   if (count > RD_MAX_MULTI_DRAW_COUNT)
      return false;
   if (stride < element_size || (stride & 3))
      return false;
   if (count <= 1)
      return true;
   return (uint64_t)(count - 1) * stride <= SIZE_MAX - element_size;
}

struct rd_draw *
rd_record_multi_draw(struct rd_command_buffer *command, struct rd_draw *state,
                     bool *initialized)
{
   if (*initialized && command->render->descriptor_arena)
      return rd_render_append_draw(command, command->render, state);
   struct rd_draw *draw = rd_record_draw(command, false);
   if (draw && !*initialized) {
      *state = *draw;
      state->barrier = false;
      *initialized = true;
   }
   return draw;
}

static bool
rd_indirect_range_valid(VkDeviceSize size, VkDeviceSize offset, uint32_t count,
                        uint32_t stride, VkDeviceSize command_size)
{
   if (count > RD_MAX_DRAW_INDIRECT_COUNT || (offset & 3))
      return false;
   if (!count)
      return true;
   if (offset > size || command_size > size - offset)
      return false;
   /* Stride is ignored when no second command will be read. */
   return count == 1 || (stride >= command_size && !(stride & 3) &&
                         (VkDeviceSize)(count - 1) * stride <= size - offset - command_size);
}

void
rd_record_indirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                   uint32_t count, uint32_t stride, bool indexed,
                   VkBuffer count_buffer_handle, VkDeviceSize count_offset)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_buffer, indirect, buffer);
   VK_FROM_HANDLE(rd_buffer, count_buffer, count_buffer_handle);
   const VkDeviceSize command_size = indexed ? sizeof(VkDrawIndexedIndirectCommand) :
                                              sizeof(VkDrawIndirectCommand);
   if ((indexed && count && !command->index_buffer) || !indirect || !indirect->memory ||
       !(indirect->vk.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) ||
       !rd_indirect_range_valid(indirect->vk.size, offset, count, stride, command_size) ||
       (count_buffer_handle && (!count_buffer || !count_buffer->memory ||
          !(count_buffer->vk.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) ||
          (count_offset & 3) || count_offset > count_buffer->vk.size ||
          sizeof(uint32_t) > count_buffer->vk.size - count_offset))) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      struct rd_draw *draw = rd_record_draw(command, false);
      if (!draw)
         return;
      draw->indexed = indexed;
      draw->indirect = indirect;
      draw->indirect_offset = offset + (VkDeviceSize)i * stride;
      draw->indirect_count = count_buffer;
      draw->indirect_count_offset = count_offset;
      draw->indirect_draw_index = i;
   }
}

