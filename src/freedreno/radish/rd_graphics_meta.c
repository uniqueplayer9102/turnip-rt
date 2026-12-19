#include "rd_graphics_internal.h"

/* --- internal clears ------------------------------------------------------ */

/* A clear is an ordinary draw of a rectangle with an internal pipeline: the
 * vertex shader places the rectangle (push dwords 4..7, NDC) at depth z
 * (dword 8), the fragment shader writes push dwords 0..3, raw, to every
 * colour output; write masks, depth and stencil state of the draw pick what
 * is cleared. Used for load-op clears and vkCmdClearAttachments.
 */
static nir_shader *
rd_clear_vs(struct rd_device *device)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
      ir3_get_compiler_options(device->compiler), "radish-clear-vs");
   nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
   pos->data.location = VARYING_SLOT_POS;
   nir_def *id = nir_load_vertex_id(&b);
   nir_def *rect = nir_load_push_constant(&b, 4, 32, nir_imm_int(&b, 16), .base = 0, .range = 36);
   nir_def *z = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 32), .base = 0, .range = 36);
   nir_def *x = nir_bcsel(&b, nir_i2b(&b, nir_iand_imm(&b, id, 1)), nir_channel(&b, rect, 2),
                          nir_channel(&b, rect, 0));
   nir_def *y = nir_bcsel(&b, nir_i2b(&b, nir_iand_imm(&b, id, 2)), nir_channel(&b, rect, 3),
                          nir_channel(&b, rect, 1));
   nir_store_var(&b, pos, nir_vec4(&b, x, y, z, nir_imm_float(&b, 1.0f)), 0xf);
   return b.shader;
}

static nir_shader *
rd_clear_fs(struct rd_device *device)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
      ir3_get_compiler_options(device->compiler), "radish-clear-fs");
   nir_def *color = nir_load_push_constant(&b, 4, 32, nir_imm_int(&b, 0), .base = 0, .range = 36);
   for (unsigned i = 0; i < RD_MAX_RTS; i++) {
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_uvec4_type(), "color");
      out->data.location = FRAG_RESULT_DATA0 + i;
      out->data.driver_location = i;
      nir_store_var(&b, out, color, 0xf);
   }
   return b.shader;
}

static struct rd_pipeline *
rd_clear_pipeline(struct rd_device *device)
{
   simple_mtx_lock(&device->meta_mutex);
   if (!device->clear_pipeline) {
      VkPipelineShaderStageNirCreateInfoMESA nir_info[2] = {
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = rd_clear_vs(device) },
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = rd_clear_fs(device) },
      };
      VkPipelineShaderStageCreateInfo stages[2] = {
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &nir_info[0],
           .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &nir_info[1],
           .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" },
      };
      VkFormat formats[RD_MAX_RTS];
      VkPipelineColorBlendAttachmentState blend[RD_MAX_RTS];
      for (unsigned i = 0; i < RD_MAX_RTS; i++) {
         formats[i] = VK_FORMAT_R8G8B8A8_UNORM;
         blend[i] = (VkPipelineColorBlendAttachmentState) { .colorWriteMask = 0xf };
      }
      VkPipelineRenderingCreateInfo rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = RD_MAX_RTS, .pColorAttachmentFormats = formats,
         .depthAttachmentFormat = VK_FORMAT_D24_UNORM_S8_UINT,
         .stencilAttachmentFormat = VK_FORMAT_D24_UNORM_S8_UINT };
      VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
      VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
      VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
         .viewportCount = 1, .scissorCount = 1 };
      VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
      VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
      VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
      VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = RD_MAX_RTS, .pAttachments = blend };
      const VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
      VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = ARRAY_SIZE(dynamic), .pDynamicStates = dynamic };
      VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36 };
      VkPipelineLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
         .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
      VkPipelineLayout layout;
      if (device->vk.dispatch_table.CreatePipelineLayout(rd_device_to_handle(device), &lci, NULL,
                                                         &layout) == VK_SUCCESS) {
         VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = &rendering, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
            .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
            .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
            .pDynamicState = &dy, .layout = layout };
         VkPipeline handle;
         if (rd_create_graphics_pipeline(device, VK_NULL_HANDLE, &info, NULL, &handle) == VK_SUCCESS)
            device->clear_pipeline = rd_pipeline_from_handle(handle);
         device->vk.dispatch_table.DestroyPipelineLayout(rd_device_to_handle(device), layout, NULL);
      }
      ralloc_free(nir_info[0].nir);
      ralloc_free(nir_info[1].nir);
   }
   simple_mtx_unlock(&device->meta_mutex);
   return device->clear_pipeline;
}

void
rd_meta_finish(struct rd_device *device)
{
   if (device->clear_pipeline)
      rd_destroy_pipeline_public(device, device->clear_pipeline, NULL);
   device->clear_pipeline = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(device->resolve_pipeline); i++) {
      if (device->resolve_pipeline[i])
         rd_destroy_pipeline_public(device, device->resolve_pipeline[i], NULL);
      device->resolve_pipeline[i] = NULL;
   }
   if (device->copy_texel_pipeline)
      rd_destroy_pipeline_public(device, device->copy_texel_pipeline, NULL);
   device->copy_texel_pipeline = NULL;
   if (device->image_copy_pipeline)
      rd_destroy_pipeline_public(device, device->image_copy_pipeline, NULL);
   device->image_copy_pipeline = NULL;
   if (device->buffer_fill_pipeline)
      rd_destroy_pipeline_public(device, device->buffer_fill_pipeline, NULL);
   device->buffer_fill_pipeline = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(device->blit_pipeline); i++) {
      if (device->blit_pipeline[i])
         rd_destroy_pipeline_public(device, device->blit_pipeline[i], NULL);
      device->blit_pipeline[i] = NULL;
   }
}

/* Append a clear of one colour attachment (color >= 0) or of depth/stencil
 * aspects (color < 0) over rect to the render. */
static void
rd_clear_draw(struct rd_pipeline *pipeline, VkRect2D rect, int color, VkImageAspectFlags aspects,
              VkClearValue value, struct rd_draw *out)
{
   struct rd_draw draw = {
      .pipeline = pipeline,
      .vertex_count = 4, .instance_count = 1,
      .viewport = { rect.offset.x, rect.offset.y, rect.extent.width, rect.extent.height, 0, 1 },
      .scissor = rect,
      .cull = VK_CULL_MODE_NONE, .front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .line_width = 1.0f, .sample_mask = 0xffff,
   };
   draw.cb.attachment_count = RD_MAX_RTS;
   if (color >= 0) {
      draw.cb.attachments[color].write_mask = 0xf;
      memcpy(draw.push, value.color.uint32, 16);
   }
   float rect_ndc[4] = { -1, -1, 1, 1 };
   memcpy(&draw.push[4], rect_ndc, sizeof(rect_ndc));
   float z = 0;
   if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) {
      z = value.depthStencil.depth;
      draw.ds.depth.test_enable = true;
      draw.ds.depth.write_enable = true;
      draw.ds.depth.compare_op = VK_COMPARE_OP_ALWAYS;
   }
   memcpy(&draw.push[8], &z, sizeof(z));
   if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) {
      draw.ds.stencil.test_enable = true;
      struct vk_stencil_test_face_state face = {
         .op = { .fail = VK_STENCIL_OP_REPLACE, .pass = VK_STENCIL_OP_REPLACE,
                 .depth_fail = VK_STENCIL_OP_REPLACE, .compare = VK_COMPARE_OP_ALWAYS },
         .compare_mask = 0xff, .write_mask = 0xff, .reference = value.depthStencil.stencil,
      };
      draw.ds.stencil.front = draw.ds.stencil.back = face;
   }
   *out = draw;
}

bool
rd_render_add_clear(struct rd_command_buffer *command, struct rd_render *render,
                    VkRect2D rect, int color, VkImageAspectFlags aspects, VkClearValue value,
                    uint32_t layer_first, uint32_t layer_count)
{
   if (!rect.extent.width || !rect.extent.height)
      return true;
   struct rd_device *device = container_of(command->vk.base.device, struct rd_device, vk);
   struct rd_pipeline *pipeline = rd_clear_pipeline(device);
   if (!pipeline) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      return false;
   }
   struct rd_draw draw;
   rd_clear_draw(pipeline, rect, color, aspects, value, &draw);
   draw.layer_first = layer_first;
   draw.layer_count = layer_count;
   return rd_render_append_draw(command, render, &draw) != NULL;
}

/* --- resolves --------------------------------------------------------------- */

/* Resolve: an internal render of the destination view with one rectangle
 * whose fragment shader fetches the samples of the source at its own pixel
 * (texelFetch of a multisampled sampled image): the average for float and
 * normalized formats, sample 0 for integers or SAMPLE_ZERO. Variants: 0
 * float average, 1 float sample 0, 2 int, 3 uint. */
static nir_shader *
rd_resolve_fs(struct rd_device *device, unsigned variant)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
      ir3_get_compiler_options(device->compiler), "radish-resolve-fs");
   enum glsl_base_type base = variant == 2 ? GLSL_TYPE_INT : variant == 3 ? GLSL_TYPE_UINT :
                              GLSL_TYPE_FLOAT;
   nir_alu_type dest = variant == 2 ? nir_type_int32 : variant == 3 ? nir_type_uint32 :
                       nir_type_float32;
   const struct glsl_type *ttype = glsl_texture_type(GLSL_SAMPLER_DIM_MS, false, base);
   nir_variable *tex = nir_variable_create(b.shader, nir_var_uniform, ttype, "src");
   tex->data.descriptor_set = 0;
   tex->data.binding = 0;
   nir_deref_instr *deref = nir_build_deref_var(&b, tex);
   nir_def *coord = nir_f2i32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2));
   coord = nir_iadd(&b, coord, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, 0), .base = 0, .range = 48));
   unsigned count = variant == 0 ? 4 : 1;
   nir_def *sum = NULL;
   for (unsigned i = 0; i < count; i++) {
      nir_tex_instr *t = nir_tex_instr_create(b.shader, 3);
      t->op = nir_texop_txf_ms;
      t->sampler_dim = GLSL_SAMPLER_DIM_MS;
      t->dest_type = dest;
      t->coord_components = 2;
      t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
      t->src[1] = nir_tex_src_for_ssa(nir_tex_src_ms_index, nir_imm_int(&b, i));
      t->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &deref->def);
      nir_def_init(&t->instr, &t->def, 4, 32);
      nir_builder_instr_insert(&b, &t->instr);
      sum = sum ? nir_fadd(&b, sum, &t->def) : &t->def;
   }
   if (count > 1)
      sum = nir_fmul_imm(&b, sum, 1.0 / count);
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
      glsl_vector_type(base, 4), "color");
   out->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, out, sum, 0xf);
   return b.shader;
}

/* An internal pipeline: the clear vertex shader (a rectangle from push
 * constants) and a fragment shader reading binding 0 of set 0. */
struct rd_pipeline *
rd_meta_pipeline(struct rd_device *device, struct rd_pipeline **slot,
                 nir_shader *(*make_fs)(struct rd_device *, unsigned), unsigned variant,
                 VkDescriptorType type)
{
   simple_mtx_lock(&device->meta_mutex);
   if (!*slot) {
      VkPipelineShaderStageNirCreateInfoMESA nir_info[2] = {
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = rd_clear_vs(device) },
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = make_fs(device, variant) },
      };
      VkPipelineShaderStageCreateInfo stages[2] = {
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &nir_info[0],
           .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
         { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &nir_info[1],
           .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" },
      };
      VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
      VkPipelineColorBlendAttachmentState blend = { .colorWriteMask = 0xf };
      VkPipelineRenderingCreateInfo rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = 1, .pColorAttachmentFormats = &format };
      VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
      VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
      VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
         .viewportCount = 1, .scissorCount = 1 };
      VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
      VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
      VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = 1, .pAttachments = &blend };
      const VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
      VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = ARRAY_SIZE(dynamic), .pDynamicStates = dynamic };
      VkDescriptorSetLayoutBinding binding = { 0, type, 1,
                                               VK_SHADER_STAGE_FRAGMENT_BIT };
      VkDescriptorSetLayoutCreateInfo slci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = 1, .pBindings = &binding };
      VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48 };
      VkDevice dev = rd_device_to_handle(device);
      const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;
      VkDescriptorSetLayout set_layout;
      VkPipelineLayout layout;
      if (disp->CreateDescriptorSetLayout(dev, &slci, NULL, &set_layout) == VK_SUCCESS) {
         VkPipelineLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
         if (disp->CreatePipelineLayout(dev, &lci, NULL, &layout) == VK_SUCCESS) {
            VkGraphicsPipelineCreateInfo info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
               .pNext = &rendering, .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
               .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
               .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &dy,
               .layout = layout };
            VkPipeline handle;
            if (rd_create_graphics_pipeline(device, VK_NULL_HANDLE, &info, NULL, &handle) == VK_SUCCESS)
               *slot = rd_pipeline_from_handle(handle);
            disp->DestroyPipelineLayout(dev, layout, NULL);
         }
         disp->DestroyDescriptorSetLayout(dev, set_layout, NULL);
      }
      ralloc_free(nir_info[0].nir);
      ralloc_free(nir_info[1].nir);
   }
   simple_mtx_unlock(&device->meta_mutex);
   return *slot;
}

static struct rd_pipeline *
rd_resolve_pipeline(struct rd_device *device, unsigned variant)
{
   return rd_meta_pipeline(device, &device->resolve_pipeline[variant], rd_resolve_fs, variant,
                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
}

/* Resolve src (multisampled) into dst over area; both views of one layer. */
static VkResult
rd_resolve_view(struct rd_device *device, struct rd_image_view *src, struct rd_image_view *dst,
                VkRect2D area, VkResolveModeFlagBits mode, int32_t dx, int32_t dy)
{
   enum pipe_format pf = vk_format_to_pipe_format(dst->vk.format);
   unsigned variant = util_format_is_pure_sint(pf) ? 2 : util_format_is_pure_uint(pf) ? 3 :
                      mode == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT ? 1 : 0;
   if (vk_format_is_depth_or_stencil(dst->vk.format))
      return VK_ERROR_FEATURE_NOT_PRESENT; /* depth/stencil resolve: not in 1.1 core */
   struct rd_pipeline *pipeline = rd_resolve_pipeline(device, variant);
   if (!pipeline)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct rd_image_view src_layer = *src;
   src_layer.vk.view_type = VK_IMAGE_VIEW_TYPE_2D;
   src_layer.vk.layer_count = 1;
   struct rd_descriptor descriptor = { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .image_view = &src_layer };
   struct rd_render render = {
      .area = area, .layers = 1, .color_count = 1, .samples = 1,
      .color[0] = { .view = dst, .load = VK_ATTACHMENT_LOAD_OP_LOAD,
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
   draw.cb.attachments[0].write_mask = 0xf;
   float rect_ndc[4] = { -1, -1, 1, 1 };
   memcpy(&draw.push[4], rect_ndc, sizeof(rect_ndc));
   draw.push[0] = dx;
   draw.push[1] = dy;
   draw.descriptors[1] = &descriptor;
   VkResult result = rd_render_append_meta_draw(&render.draws, &draw) ?
      rd_execute_render(device, &render, NULL) : VK_ERROR_OUT_OF_HOST_MEMORY;
   util_dynarray_fini(&render.draws);
   return result;
}

VkResult
rd_render_resolves(struct rd_device *device, const struct rd_render *render)
{
   for (unsigned i = 0; i < render->color_count; i++) {
      const struct rd_render_attachment *a = &render->color[i];
      if (!a->view || !a->resolve)
         continue;
      VkResult result = rd_resolve_view(device, a->view, a->resolve, render->area, a->resolve_mode,
                                        0, 0);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

/* --- blits, image resolves, depth/stencil image clears ------------------------ */

/* A view for an internal render or sample: one level, one layer (or the
 * whole depth of a 3D level for a 3D view, or one slice of it for a 2D view
 * of a 3D image, addressed by base_array_layer). */
void
rd_internal_view(struct rd_image_view *view, struct rd_image *image, VkImageViewType type,
                 VkImageAspectFlags aspects, uint32_t level, uint32_t layer)
{
   memset(view, 0, sizeof(*view));
   struct vk_image_view *v = &view->vk;
   v->image = &image->vk;
   v->view_type = type;
   v->format = v->view_format = image->vk.format;
   v->aspects = aspects;
   v->base_mip_level = level;
   v->level_count = 1;
   v->base_array_layer = layer;
   v->layer_count = 1;
   v->extent = vk_image_mip_level_extent(&image->vk, level);
   if (type != VK_IMAGE_VIEW_TYPE_3D)
      v->extent.depth = 1;
   v->swizzle = (VkComponentMapping) { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                       VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
}

static VkImageViewType
rd_internal_view_type(const struct rd_image *image)
{
   return image->vk.image_type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D :
          image->vk.image_type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
}

/* Blit fragment shader: textureLod(src, coord, 0) with
 *    coord.xy = frag_coord.xy * push[0..1] + push[2..3]   (normalized)
 *    coord.z  = push[9]                                    (3D only)
 * Variant = dim * 3 + type: dim 0 1D, 1 2D, 2 3D; type 0 float, 1 int, 2 uint. */
static nir_shader *
rd_blit_fs(struct rd_device *device, unsigned variant)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
      ir3_get_compiler_options(device->compiler), "radish-blit-fs");
   unsigned dim = variant / 3, type = variant % 3;
   enum glsl_base_type base = type == 1 ? GLSL_TYPE_INT : type == 2 ? GLSL_TYPE_UINT :
                              GLSL_TYPE_FLOAT;
   nir_alu_type dest = type == 1 ? nir_type_int32 : type == 2 ? nir_type_uint32 : nir_type_float32;
   enum glsl_sampler_dim sdim = dim == 0 ? GLSL_SAMPLER_DIM_1D : dim == 1 ? GLSL_SAMPLER_DIM_2D :
                                GLSL_SAMPLER_DIM_3D;
   nir_variable *tex = nir_variable_create(b.shader, nir_var_uniform,
      glsl_sampler_type(sdim, false, false, base), "src");
   tex->data.descriptor_set = 0;
   tex->data.binding = 0;
   nir_deref_instr *deref = nir_build_deref_var(&b, tex);
   nir_def *scale_bias = nir_load_push_constant(&b, 4, 32, nir_imm_int(&b, 0), .base = 0, .range = 48);
   nir_def *frag = nir_load_frag_coord(&b);
   /* no ffma on a5xx: multiply and add */
   nir_def *u = nir_fadd(&b, nir_fmul(&b, nir_channel(&b, frag, 0), nir_channel(&b, scale_bias, 0)),
                         nir_channel(&b, scale_bias, 2));
   nir_def *v = nir_fadd(&b, nir_fmul(&b, nir_channel(&b, frag, 1), nir_channel(&b, scale_bias, 1)),
                         nir_channel(&b, scale_bias, 3));
   nir_def *coord = dim == 0 ? u : dim == 1 ? nir_vec2(&b, u, v) :
      nir_vec3(&b, u, v, nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 36), .base = 0, .range = 48));
   nir_tex_instr *t = nir_tex_instr_create(b.shader, 4);
   t->op = nir_texop_txl;
   t->sampler_dim = sdim;
   t->dest_type = dest;
   t->coord_components = dim + 1;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, 0));
   t->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &deref->def);
   t->src[3] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &deref->def);
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(&b, &t->instr);
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
      glsl_vector_type(base, 4), "color");
   out->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, out, &t->def, 0xf);
   return b.shader;
}

unsigned
rd_format_type(VkFormat format)
{
   enum pipe_format pf = vk_format_to_pipe_format(format);
   return util_format_is_pure_sint(pf) ? 1 : util_format_is_pure_uint(pf) ? 2 : 0;
}

/* One destination layer/slice of a scaled blit. */
static VkResult
rd_blit_layer(struct rd_device *device, const struct rd_blit *blit, struct rd_pipeline *pipeline,
              uint32_t src_layer, uint32_t dst_layer, float src_w)
{
   struct rd_image_view src, dst;
   VkImageViewType src_type = rd_internal_view_type(blit->src);
   rd_internal_view(&src, blit->src, src_type, VK_IMAGE_ASPECT_COLOR_BIT, blit->src_level,
                    src_type == VK_IMAGE_VIEW_TYPE_3D ? 0 : src_layer);
   rd_internal_view(&dst, blit->dst, blit->dst->vk.image_type == VK_IMAGE_TYPE_1D ?
                    VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D,
                    VK_IMAGE_ASPECT_COLOR_BIT, blit->dst_level, dst_layer);
   const int32_t (*d)[3] = blit->dst_offsets, (*sr)[3] = blit->src_offsets;
   int32_t x0 = MIN2(d[0][0], d[1][0]), x1 = MAX2(d[0][0], d[1][0]);
   int32_t y0 = MIN2(d[0][1], d[1][1]), y1 = MAX2(d[0][1], d[1][1]);
   if (x0 == x1 || y0 == y1)
      return VK_SUCCESS;
   VkRect2D area = { { x0, y0 }, { x1 - x0, y1 - y0 } };
   VkExtent3D se = src.vk.extent;
   float scale_bias[4];
   for (unsigned c = 0; c < 2; c++) {
      double size = c ? se.height : se.width;
      double scale = (double)(sr[1][c] - sr[0][c]) / (d[1][c] - d[0][c]);
      scale_bias[c] = scale / size;
      scale_bias[c + 2] = (sr[0][c] - d[0][c] * scale) / size;
   }
   VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = blit->filter, .minFilter = blit->filter,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
   struct vk_sampler_state state;
   vk_sampler_state_init(&state, &sci);
   struct rd_descriptor descriptor = { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .image_view = &src, .has_sampler = true };
   rd_sampler_descriptor(&state, descriptor.sampler);
   struct rd_render render = {
      .area = area, .layers = 1, .color_count = 1, .samples = 1,
      .color[0] = { .view = &dst, .load = VK_ATTACHMENT_LOAD_OP_LOAD,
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
   draw.cb.attachments[0].write_mask = 0xf;
   memcpy(draw.push, scale_bias, sizeof(scale_bias));
   float rect_ndc[4] = { -1, -1, 1, 1 };
   memcpy(&draw.push[4], rect_ndc, sizeof(rect_ndc));
   memcpy(&draw.push[9], &src_w, sizeof(src_w));
   draw.descriptors[1] = &descriptor;
   VkResult result = rd_render_append_meta_draw(&render.draws, &draw) ?
      rd_execute_render(device, &render, NULL) : VK_ERROR_OUT_OF_HOST_MEMORY;
   util_dynarray_fini(&render.draws);
   return result;
}

static VkResult
rd_execute_scaled_blit(struct rd_device *device, const struct rd_blit *blit)
{
   if (vk_format_is_depth_or_stencil(blit->src->vk.format) ||
       vk_format_is_depth_or_stencil(blit->dst->vk.format))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   unsigned dim = blit->src->vk.image_type == VK_IMAGE_TYPE_1D ? 0 :
                  blit->src->vk.image_type == VK_IMAGE_TYPE_3D ? 2 : 1;
   unsigned variant = dim * 3 + rd_format_type(blit->src->vk.format);
   struct rd_pipeline *pipeline = rd_meta_pipeline(device, &device->blit_pipeline[variant],
      rd_blit_fs, variant, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
   if (!pipeline)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   const int32_t (*d)[3] = blit->dst_offsets, (*sr)[3] = blit->src_offsets;
   if (blit->dst->vk.image_type == VK_IMAGE_TYPE_3D || dim == 2) {
      /* one render per destination slice; the source depth follows the
       * same mapping as x and y (3D to 3D), or stays at the layer */
      int32_t z0 = MIN2(d[0][2], d[1][2]), z1 = MAX2(d[0][2], d[1][2]);
      uint32_t src_depth = vk_image_mip_level_extent(&blit->src->vk, blit->src_level).depth;
      for (int32_t z = z0; z < z1; z++) {
         float w = 0;
         if (dim == 2) {
            double scale = (double)(sr[1][2] - sr[0][2]) / (d[1][2] - d[0][2]);
            w = (sr[0][2] + (z + 0.5 - d[0][2]) * scale) / src_depth;
         }
         uint32_t dst_layer = blit->dst->vk.image_type == VK_IMAGE_TYPE_3D ? z : blit->dst_layer;
         VkResult result = rd_blit_layer(device, blit, pipeline, blit->src_layer, dst_layer, w);
         if (result != VK_SUCCESS)
            return result;
      }
      return VK_SUCCESS;
   }
   for (uint32_t i = 0; i < blit->layers; i++) {
      VkResult result = rd_blit_layer(device, blit, pipeline, blit->src_layer + i,
                                      blit->dst_layer + i, 0);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

static VkResult
rd_execute_image_resolve(struct rd_device *device, const struct rd_blit *blit)
{
   const int32_t (*sr)[3] = blit->src_offsets, (*d)[3] = blit->dst_offsets;
   VkRect2D area = { { d[0][0], d[0][1] },
                     { d[1][0] - d[0][0], d[1][1] - d[0][1] } };
   /* A resolve to a 3D destination writes one slice at dstOffset.z. */
   bool dst3d = blit->dst->vk.image_type == VK_IMAGE_TYPE_3D;
   uint32_t dst_first = dst3d ? (uint32_t)d[0][2] : blit->dst_layer;
   for (uint32_t i = 0; i < blit->layers; i++) {
      struct rd_image_view src, dst;
      rd_internal_view(&src, blit->src, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                       blit->src_level, blit->src_layer + i);
      rd_internal_view(&dst, blit->dst, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                       blit->dst_level, dst_first + i);
      VkResult result = rd_resolve_view(device, &src, &dst, area, VK_RESOLVE_MODE_AVERAGE_BIT,
                                        sr[0][0] - d[0][0], sr[0][1] - d[0][1]);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

static VkResult
rd_execute_clear_ds(struct rd_device *device, const struct rd_blit *blit)
{
   struct rd_pipeline *pipeline = rd_clear_pipeline(device);
   if (!pipeline)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct rd_image *image = blit->dst;
   for (uint32_t l = 0; l < blit->levels; l++) {
      VkExtent3D extent = vk_image_mip_level_extent(&image->vk, blit->dst_level + l);
      for (uint32_t i = 0; i < blit->layers; i++) {
         struct rd_image_view view;
         rd_internal_view(&view, image, VK_IMAGE_VIEW_TYPE_2D, vk_format_aspects(image->vk.format),
                          blit->dst_level + l, blit->dst_layer + i);
         VkRect2D area = { { 0, 0 }, { extent.width, extent.height } };
         struct rd_render render = { .area = area, .layers = 1, .samples = image->vk.samples };
         if (vk_format_has_depth(image->vk.format))
            render.depth.view = &view;
         if (vk_format_has_stencil(image->vk.format))
            render.stencil.view = &view;
         util_dynarray_init(&render.draws, NULL);
         VkClearValue value = { .depthStencil = blit->clear };
         struct rd_draw draw;
         rd_clear_draw(pipeline, area, -1, blit->aspects, value, &draw);
          VkResult result = rd_render_append_meta_draw(&render.draws, &draw) ?
             rd_execute_render(device, &render, NULL) : VK_ERROR_OUT_OF_HOST_MEMORY;
         util_dynarray_fini(&render.draws);
         if (result != VK_SUCCESS)
            return result;
      }
   }
   return VK_SUCCESS;
}

VkResult
rd_execute_blit(struct rd_device *device, const struct rd_blit *blit)
{
   if (!blit->dst->memory || (blit->src && !blit->src->memory))
      return VK_ERROR_UNKNOWN;
   switch (blit->kind) {
   case RD_BLIT_SCALED: return rd_execute_scaled_blit(device, blit);
   case RD_BLIT_RESOLVE: return rd_execute_image_resolve(device, blit);
   case RD_BLIT_CLEAR_DS: return rd_execute_clear_ds(device, blit);
   }
   return VK_ERROR_UNKNOWN;
}

