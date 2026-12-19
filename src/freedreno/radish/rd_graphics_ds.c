#include "rd_graphics_internal.h"

/* --- depth/stencil in bypass mode ---------------------------------------------
 *
 * In bypass (sysmem) rendering the a5xx depth and stencil units write their
 * buffers in the TILE5_3 layout (4x4 texel blocks, 2x2-interleaved inside,
 * with a macro-tile swizzle), whatever the pitch register says; texture
 * fetch and colour targets with tile mode 3 use the same layout. Depth and
 * stencil images stay linear, so a render with a depth/stencil attachment
 * draws into a tiled scratch copy: the render area is converted from the
 * image into the scratch first when any aspect loads, and back afterwards
 * for the aspects that store. Both conversions are draws that fetch one
 * texel and write it, as unsigned integers of the texel's size, so they are
 * bit exact.
 */
struct rd_ds_scratch {
   struct rd_image image;
   struct rd_memory memory;
};

/* The depth/stencil image as a single-sample uint colour image of the same
 * memory (samples folded into the texel). */
static VkFormat
rd_ds_copy_format(VkFormat format, VkSampleCountFlagBits samples)
{
   bool ms = samples != VK_SAMPLE_COUNT_1_BIT;
   switch (format) {
   case VK_FORMAT_D16_UNORM: return ms ? VK_FORMAT_R16G16B16A16_UINT : VK_FORMAT_R16_UINT;
   case VK_FORMAT_D32_SFLOAT: return ms ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32_UINT;
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D24_UNORM_S8_UINT: return ms ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R8G8B8A8_UINT;
   case VK_FORMAT_S8_UINT: return ms ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8_UINT;
   default: return VK_FORMAT_UNDEFINED;
   }
}

static void
rd_ds_alias(struct rd_image *out, const struct rd_image *image, VkFormat format)
{
   *out = *image;
   out->vk.format = format;
   out->texel_size = image->texel_size * image->vk.samples;
   out->vk.samples = VK_SAMPLE_COUNT_1_BIT;
}

static bool
rd_ds_scratch_init(struct rd_device *device, struct rd_ds_scratch *scratch,
                   const struct rd_image *image, VkExtent3D extent)
{
   memset(scratch, 0, sizeof(*scratch));
   struct rd_image *tiled = &scratch->image;
   tiled->vk.format = image->vk.format;
   tiled->vk.image_type = VK_IMAGE_TYPE_2D;
   tiled->vk.samples = image->vk.samples;
   tiled->vk.extent = (VkExtent3D) { MAX2(extent.width, FDL_LINEAR_FALLBACK_THRESHOLD), extent.height, 1 };
   tiled->vk.mip_levels = 1;
   tiled->vk.array_layers = 1;
   tiled->texel_size = image->texel_size;
   const struct fdl_image_params params = {
      .format = vk_format_to_pipe_format(image->vk.format), .nr_samples = image->vk.samples,
      /* at least 16 wide: narrower levels fall back to linear in fdl, but the
       * depth unit tiles anyway */
      .width0 = MAX2(extent.width, FDL_LINEAR_FALLBACK_THRESHOLD), .height0 = extent.height,
      .depth0 = 1, .mip_levels = 1, .array_size = 1, .tile_mode = TILE5_3,
   };
   fdl5_layout_image(&tiled->native_layout, &params);
   tiled->native_layout.mip_levels = 1;
   struct rd_image_level *level = &tiled->levels[0];
   level->offset = fdl_surface_offset(&tiled->native_layout, 0, 0);
   level->row_pitch = fdl_pitch(&tiled->native_layout, 0);
   level->depth_pitch = tiled->native_layout.slices[0].size0;
   level->size = level->array_pitch = level->depth_pitch;
   tiled->size = tiled->native_layout.size;
   scratch->memory.bo = fd_bo_new(device->fd, align64(tiled->size, 4096), 0, "radish-ds-tiles");
   tiled->memory = &scratch->memory;
   return scratch->memory.bo != NULL;
}

/* Copy-texel fragment shader: texelFetch(src, frag_coord.xy) as uvec4. */
static nir_shader *
rd_copy_texel_fs(struct rd_device *device, unsigned variant)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
      ir3_get_compiler_options(device->compiler), "radish-copy-texel-fs");
   nir_variable *tex = nir_variable_create(b.shader, nir_var_uniform,
      glsl_texture_type(GLSL_SAMPLER_DIM_2D, false, GLSL_TYPE_UINT), "src");
   tex->data.descriptor_set = 0;
   tex->data.binding = 0;
   nir_deref_instr *deref = nir_build_deref_var(&b, tex);
   nir_def *coord = nir_f2i32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2));
   nir_tex_instr *t = nir_tex_instr_create(b.shader, 3);
   t->op = nir_texop_txf;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->dest_type = nir_type_uint32;
   t->coord_components = 2;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
   t->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &deref->def);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(&b, &t->instr);
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_uvec4_type(), "color");
   out->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, out, &t->def, 0xf);
   return b.shader;
}

static VkResult
rd_copy_texels(struct rd_device *device, struct rd_image *src, uint32_t src_level, uint32_t src_layer,
                struct rd_image *dst, uint32_t dst_level, uint32_t dst_layer, VkRect2D area,
                uint32_t write_mask, struct rd_submit_window *window)
{
   struct rd_pipeline *pipeline = rd_meta_pipeline(device, &device->copy_texel_pipeline,
      rd_copy_texel_fs, 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
   if (!pipeline)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct rd_image_view src_view, dst_view;
   rd_internal_view(&src_view, src, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, src_level, src_layer);
   rd_internal_view(&dst_view, dst, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, dst_level, dst_layer);
   struct rd_descriptor descriptor = { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .image_view = &src_view };
   struct rd_render render = {
      .area = area, .layers = 1, .color_count = 1, .samples = 1,
      .color[0] = { .view = &dst_view, .load = VK_ATTACHMENT_LOAD_OP_LOAD,
                    .store = VK_ATTACHMENT_STORE_OP_STORE },
   };
   util_dynarray_init(&render.draws, NULL);
   struct rd_draw draw = {
      .pipeline = pipeline, .vertex_count = 4, .instance_count = 1,
      .viewport = { area.offset.x, area.offset.y, area.extent.width, area.extent.height, 0, 1 },
      .scissor = area, .cull = VK_CULL_MODE_NONE, .front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .line_width = 1.0f, .sample_mask = 0xffff,
   };
   draw.cb.attachment_count = 1;
   draw.cb.attachments[0].write_mask = write_mask;
   float rect_ndc[4] = { -1, -1, 1, 1 };
   memcpy(&draw.push[4], rect_ndc, sizeof(rect_ndc));
   draw.descriptors[1] = &descriptor;
   VkResult result = rd_render_append_meta_draw(&render.draws, &draw) ?
      rd_execute_render_direct(device, &render, window, NULL) : VK_ERROR_OUT_OF_HOST_MEMORY;
   util_dynarray_fini(&render.draws);
   return result;
}

VkResult
rd_execute_render_tiled_ds(struct rd_device *device, const struct rd_render *render,
                           struct rd_submit_window *window)
{
   if (!debug_get_option_async_depth_stencil())
      window = NULL;
   const struct rd_image_view *view = render->depth.view ? render->depth.view : render->stencil.view;
   struct rd_image *image = container_of(view->vk.image, struct rd_image, vk);
   if (!image->memory)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   VkFormat copy_format = rd_ds_copy_format(image->vk.format, image->vk.samples);
   if (copy_format == VK_FORMAT_UNDEFINED)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   uint32_t level = view->vk.base_mip_level, layer = view->vk.base_array_layer;
   VkExtent3D extent = vk_image_mip_level_extent(&image->vk, level);
   /* the part of the render area inside the attachment */
   VkRect2D area = render->area;
   int32_t x1 = MIN2((int64_t)area.offset.x + area.extent.width, extent.width);
   int32_t y1 = MIN2((int64_t)area.offset.y + area.extent.height, extent.height);
   area.offset.x = MAX2(area.offset.x, 0);
   area.offset.y = MAX2(area.offset.y, 0);
   area.extent.width = MAX2(x1 - area.offset.x, 0);
   area.extent.height = MAX2(y1 - area.offset.y, 0);

   bool has_depth = vk_format_has_depth(image->vk.format), has_stencil = vk_format_has_stencil(image->vk.format);
   bool depth = has_depth && render->depth.view, stencil = has_stencil && render->stencil.view;
   bool load = (depth && render->depth.load == VK_ATTACHMENT_LOAD_OP_LOAD) ||
               (stencil && render->stencil.load == VK_ATTACHMENT_LOAD_OP_LOAD) ||
               /* an aspect the render does not touch is kept */
               (has_depth && has_stencil && (!depth || !stencil));
   bool store_depth = depth && render->depth.store == VK_ATTACHMENT_STORE_OP_STORE;
   bool store_stencil = stencil && render->stencil.store == VK_ATTACHMENT_STORE_OP_STORE;
   uint32_t store_mask = 0xf;
   if (has_depth && has_stencil && image->vk.samples == VK_SAMPLE_COUNT_1_BIT)
      store_mask = (store_depth ? 0x7 : 0) | (store_stencil ? 0x8 : 0);
   else if (!store_depth && !store_stencil)
      store_mask = 0;

   struct rd_ds_scratch scratch;
   if (!rd_ds_scratch_init(device, &scratch, image, extent))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct rd_image linear_alias, tiled_alias;
   rd_ds_alias(&linear_alias, image, copy_format);
   rd_ds_alias(&tiled_alias, &scratch.image, copy_format);
   VkResult result = VK_SUCCESS;
   if (load && area.extent.width && area.extent.height)
      result = rd_copy_texels(device, &linear_alias, level, layer, &tiled_alias, 0, 0, area, 0xf, window);
   if (result == VK_SUCCESS) {
      struct rd_image_view tiled_view;
      rd_internal_view(&tiled_view, &scratch.image, VK_IMAGE_VIEW_TYPE_2D, view->vk.aspects, 0, 0);
      tiled_view.vk.extent.height = view->vk.extent.height;
      struct rd_render tiled_render = *render;
      if (tiled_render.depth.view)
         tiled_render.depth.view = &tiled_view;
      if (tiled_render.stencil.view)
         tiled_render.stencil.view = &tiled_view;
      /* A pipeline barrier inside the render (feedback through an input
       * attachment) splits it: the draws before it are rendered and the
       * tiled depth/stencil is stored to the image, so later draws read
       * it, then rendering continues in the same scratch. */
      unsigned ndraws = util_dynarray_num_elements(&render->draws, struct rd_draw);
      const struct rd_draw *draws = util_dynarray_begin(&render->draws);
      unsigned start = 0;
      while (result == VK_SUCCESS && start <= ndraws) {
         unsigned end = start + 1;
         while (end < ndraws && !draws[end].barrier)
            end++;
         if (end > ndraws)
            end = ndraws;
         bool last = end >= ndraws;
         struct rd_render segment = tiled_render;
         segment.draws.data = (void *)(draws + start);
         segment.draws.size = segment.draws.capacity = (end - start) * sizeof(struct rd_draw);
         struct util_dynarray queries;
         util_dynarray_init(&queries, NULL);
         util_dynarray_foreach(&render->queries, struct rd_render_query, op) {
            if (op->draw_index < start || (op->draw_index >= end && !last))
               continue;
            struct rd_render_query q = *op;
            q.draw_index -= start;
             if (!rd_render_append_query(&queries, &q)) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
                break;
             }
         }
         segment.queries = queries;
         if (start) {
            /* continue from what the scratch holds */
            segment.depth.load = segment.stencil.load = VK_ATTACHMENT_LOAD_OP_LOAD;
            for (unsigned i = 0; i < segment.color_count; i++)
               if (segment.color[i].load != VK_ATTACHMENT_LOAD_OP_NONE_KHR)
                  segment.color[i].load = VK_ATTACHMENT_LOAD_OP_LOAD;
         }
         if (!last) {
            for (unsigned i = 0; i < segment.color_count; i++)
               segment.color[i].resolve = NULL;
         }
          if (result == VK_SUCCESS)
             result = rd_execute_render_direct(device, &segment, window, NULL);
         util_dynarray_fini(&queries);
         if (result == VK_SUCCESS && !last && area.extent.width && area.extent.height)
            result = rd_copy_texels(device, &tiled_alias, 0, 0, &linear_alias, level, layer, area,
                                     has_depth && has_stencil && image->vk.samples == VK_SAMPLE_COUNT_1_BIT ?
                                     (depth ? 0x7 : 0) | (stencil ? 0x8 : 0) : 0xf, window);
         if (last)
            break;
         start = end;
      }
   }
   if (result == VK_SUCCESS && store_mask && area.extent.width && area.extent.height)
      result = rd_copy_texels(device, &tiled_alias, 0, 0, &linear_alias, level, layer, area, store_mask, window);
   fd_bo_del(scratch.memory.bo);
   return result;
}
