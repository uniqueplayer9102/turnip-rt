#include "rd_graphics_internal.h"

/* --- pipelines ------------------------------------------------------------ */

static VkResult
rd_gfx_upload(struct rd_device *device, struct rd_gfx_shader *shader)
{
   struct ir3_shader_variant *v = shader->v;
   if (v->pvtmem_size || v->info.size > UINT32_MAX - 127)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   shader->bo = fd_bo_new(device->fd, align(v->info.size, 128), FD_BO_GPUREADONLY,
                          "radish-gfx-shader");
   if (!shader->bo)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   void *map = fd_bo_map(shader->bo);
   if (!map)
      return VK_ERROR_MEMORY_MAP_FAILED;
   memcpy(map, v->bin, v->info.size);
   return VK_SUCCESS;
}

static void
rd_gfx_upload_binning_vs(struct rd_device *device, struct rd_gfx_pipeline *gfx)
{
   if (!gfx->vs.v || !gfx->vs.v->binning)
      return;
   gfx->vs_binning.v = gfx->vs.v->binning;
   gfx->vs_binning.res = gfx->vs.res;
   gfx->vs_binning.push_first = gfx->vs.push_first;
   gfx->vs_binning.push_end = gfx->vs.push_end;
   if (rd_gfx_upload(device, &gfx->vs_binning) != VK_SUCCESS) {
      if (gfx->vs_binning.bo)
         fd_bo_del(gfx->vs_binning.bo);
      gfx->vs_binning.bo = NULL;
      gfx->vs_binning.v = NULL;
   }
}

/* Buffers in graphics stages are read through global loads from addresses
 * the driver puts in the const file after the push constants (graphics
 * stages have no SSBO state on a5xx's vertex side). Stores and atomics need
 * vertexPipelineStoresAndAtomics / fragmentStoresAndAtomics, which are not
 * advertised.
 */

struct rd_gfx_lower { bool failed; bool ibo; unsigned buffer_count; };

static bool
rd_gfx_lower_buffer(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct rd_gfx_lower *state = data;
   /* fragment shaders keep SSBO and image access on the IBO path */
   if (state->ibo)
      return false;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo: {
      if (intr->def.bit_size != 32 ||
          !state->buffer_count ||
          (nir_src_is_const(intr->src[0]) && nir_src_as_uint(intr->src[0]) >= state->buffer_count)) {
         if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
            fprintf(stderr, "radish: graphics buffer load: bits %u\n", intr->def.bit_size);
         state->failed = true;
         return false;
      }
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *address;
      if (nir_src_is_const(intr->src[0])) {
         unsigned slot = nir_src_as_uint(intr->src[0]);
         address = nir_load_const_ir3(b, 2, 32, nir_imm_int(b, 0),
                                      .base = RD_GFX_PUSH_DWORDS + 2 * slot);
      } else {
         /* an index the optimizer could not fold (e.g. through a loop):
          * select among the buffer addresses */
         nir_def *index = intr->src[0].ssa;
         address = nir_load_const_ir3(b, 2, 32, nir_imm_int(b, 0), .base = RD_GFX_PUSH_DWORDS);
         for (unsigned slot = 1; slot < state->buffer_count; slot++) {
            nir_def *a = nir_load_const_ir3(b, 2, 32, nir_imm_int(b, 0),
                                            .base = RD_GFX_PUSH_DWORDS + 2 * slot);
            address = nir_bcsel(b, nir_ieq_imm(b, index, slot), a, address);
         }
      }
      nir_def *value;
      if (nir_src_is_const(intr->src[1])) {
         value = nir_load_global_offset(b, intr->def.num_components, 32,
                                        nir_pack_64_2x32(b, address), intr->src[1].ssa,
                                         .align_mul = nir_intrinsic_align_mul(intr),
                                         .align_offset = nir_intrinsic_align_offset(intr),
                                         .access = nir_intrinsic_access(intr));
      } else {
         /* a dynamic offset (indexed uniform arrays): add it to the address
          * in 32-bit halves with the carry */
         nir_def *lo = nir_channel(b, address, 0), *hi = nir_channel(b, address, 1);
         nir_def *sum = nir_iadd(b, lo, intr->src[1].ssa);
         hi = nir_iadd(b, hi, nir_b2i32(b, nir_ult(b, sum, lo)));
         value = nir_load_global_offset(b, intr->def.num_components, 32,
                                        nir_pack_64_2x32_split(b, sum, hi), nir_imm_int(b, 0),
                                         .align_mul = nir_intrinsic_align_mul(intr),
                                         .align_offset = nir_intrinsic_align_offset(intr),
                                         .access = nir_intrinsic_access(intr));
      }
      nir_def_replace(&intr->def, value);
      return true;
   }
   case nir_intrinsic_get_ssbo_size: {
      if (intr->def.bit_size != 32 || !state->buffer_count ||
          (nir_src_is_const(intr->src[0]) && nir_src_as_uint(intr->src[0]) >= state->buffer_count)) {
         state->failed = true;
         return false;
      }
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *size = nir_load_const_ir3(b, 1, 32, nir_imm_int(b, 0),
         .base = RD_GFX_BUFFER_SIZE_DWORD +
                 (nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0));
      if (!nir_src_is_const(intr->src[0])) {
         for (unsigned slot = 1; slot < state->buffer_count; slot++) {
            nir_def *other = nir_load_const_ir3(b, 1, 32, nir_imm_int(b, 0),
               .base = RD_GFX_BUFFER_SIZE_DWORD + slot);
            size = nir_bcsel(b, nir_ieq_imm(b, intr->src[0].ssa, slot), other, size);
         }
      }
      nir_def_replace(&intr->def, size);
      return true;
   }
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      state->failed = true;
      return false;
   default:
      if (!strncmp(nir_intrinsic_infos[intr->intrinsic].name, "image_", 6)) {
         if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
            fprintf(stderr, "radish: graphics shader uses %s\n",
                    nir_intrinsic_infos[intr->intrinsic].name);
         state->failed = true;
      }
      return false;
   }
}

/* subpassLoad(ia[, sample]) -> texelFetch(ia, ivec2(gl_FragCoord.xy) + offset[, sample])
 * on a non-arrayed 2D (or 2D multisample) texture. */
static bool
rd_local_read_input_index_valid(nir_shader *nir)
{
   nir_foreach_variable_with_modes(var, nir, nir_var_uniform) {
      const struct glsl_type *type = glsl_without_array(var->type);
      if (glsl_type_is_image(type) &&
          (glsl_get_sampler_dim(type) == GLSL_SAMPLER_DIM_SUBPASS ||
           glsl_get_sampler_dim(type) == GLSL_SAMPLER_DIM_SUBPASS_MS) &&
          (var->data.index != 0 || glsl_type_is_array(var->type)))
         return false;
   }
   return true;
}

static bool
rd_lower_subpass_load(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_image_deref_load &&
       intr->intrinsic != nir_intrinsic_image_deref_input_attachment_load)
      return false;
   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   enum glsl_sampler_dim dim = glsl_get_sampler_dim(deref->type);
   if (dim != GLSL_SAMPLER_DIM_SUBPASS && dim != GLSL_SAMPLER_DIM_SUBPASS_MS)
      return false;
   bool ms = dim == GLSL_SAMPLER_DIM_SUBPASS_MS;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *pos = nir_f2i32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2));
   pos = nir_iadd(b, pos, nir_trim_vector(b, intr->src[1].ssa, 2));
   if (!ms && rd_gmem_fp16_subpass_enabled()) {
      /* Zero for ordinary renders; in GMEM the descriptor covers one tile. */
      nir_def *params = nir_load_const_ir3(b, 4, 32, nir_imm_int(b, 0), .base = RD_GFX_VIEW_DWORD);
      pos = nir_isub(b, pos, nir_vec2(b, nir_channel(b, params, 1), nir_channel(b, params, 2)));
   }
   /* the layer is the view (multiview), 0 otherwise */
   pos = nir_vec3(b, nir_channel(b, pos, 0), nir_channel(b, pos, 1), nir_load_view_index(b));
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
   tex->op = ms ? nir_texop_txf_ms : nir_texop_txf;
   tex->sampler_dim = ms ? GLSL_SAMPLER_DIM_MS : GLSL_SAMPLER_DIM_2D;
   tex->is_array = true;
   tex->dest_type = nir_intrinsic_dest_type(intr);
   tex->coord_components = 3;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, pos);
   tex->src[1] = ms ? nir_tex_src_for_ssa(nir_tex_src_ms_index, intr->src[2].ssa) :
                      nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &deref->def);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   nir_def *result = &tex->def;
   if (intr->def.num_components != 4)
      result = nir_trim_vector(b, result, intr->def.num_components);
   nir_def_replace(&intr->def, result);
   return true;
}

/* dFdxFine/dFdyFine: the a5xx has no dsxpp/dsypp (a6xx instructions);
 * its dsx/dsy differences are taken within the quad row/column of each
 * pixel, which is what the fine derivatives need. */
static bool
rd_lower_fine_derivatives(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic == nir_intrinsic_ddx_fine)
      intr->intrinsic = nir_intrinsic_ddx;
   else if (intr->intrinsic == nir_intrinsic_ddy_fine)
      intr->intrinsic = nir_intrinsic_ddy;
   else
      return false;
   return true;
}

/* gl_PointCoord: a VARYING_SLOT_PNTC input, which the VPC fills with the
 * point-sprite coordinate (VPC_VARYING_PS_REPL_MODE). */
static bool
rd_lower_point_coord(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_point_coord)
      return false;
   nir_variable **var = data;
   if (!*var) {
      *var = nir_variable_create(b->shader, nir_var_shader_in, glsl_vec_type(2), "radish_point_coord");
      (*var)->data.location = VARYING_SLOT_PNTC;
      (*var)->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_load_var(b, *var));
   return true;
}

/* gl_ViewIndex: the driver constant the multiview replay sets per view */
static bool
rd_lower_view_index(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_view_index)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_load_const_ir3(b, 1, 32, nir_imm_int(b, 0),
                                                  .base = RD_GFX_VIEW_DWORD));
   return true;
}

static void
rd_gfx_push_range(struct rd_gfx_shader *shader, const struct vk_pipeline_layout *layout,
                  VkShaderStageFlagBits stage, bool trim)
{
   shader->push_first = 0;
   shader->push_end = trim ? 0 : RD_GFX_PUSH_DWORDS;
   if (!trim)
      return;

   /* Vulkan allows a stage to appear in at most one range. The packet
    * addresses vec4s; keep the enclosing vec4 even for a scalar at its end. */
   for (uint32_t i = 0; i < layout->push_range_count; i++) {
      const VkPushConstantRange *r = &layout->push_ranges[i];
      if (!(r->stageFlags & stage))
         continue;
      uint64_t end = (uint64_t)r->offset + r->size;
      shader->push_first = MIN2(r->offset / 16 * 4, RD_GFX_PUSH_DWORDS);
      shader->push_end = MIN2(DIV_ROUND_UP(end, 16) * 4, RD_GFX_PUSH_DWORDS);
      break;
   }
}

static VkResult
rd_gfx_compile(struct rd_device *device, struct rd_pipeline *pipeline,
               struct rd_gfx_shader *shader,
               VkPipelineCache cache, const VkPipelineShaderStageCreateInfo *stage,
               VkPipelineCreateFlags flags)
{
   shader->res = vk_zalloc(&device->vk.alloc, sizeof(struct rd_pipeline), 8,
                           VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!shader->res)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   shader->res->layout = pipeline->layout;
   shader->res->compile_flags = flags;
   rd_gfx_push_range(shader, pipeline->layout, stage->stage, debug_get_option_gfx_push_ranges());
   /* Prototype eligibility uses SPIR-V input indices, not serialized resource
    * metadata. Compile afresh rather than trust a cache without that field. */
   if (debug_get_option_local_read_prototype())
      cache = VK_NULL_HANDLE;
   if (!rd_subgroup_stage_valid(stage, device->vk.enabled_features.subgroupSizeControl,
                                device->vk.enabled_features.computeFullSubgroups))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   bool cached = rd_pipeline_cache_restore(device, shader->res, cache, stage, flags);
   if (debug_get_bool_option("RADISH_GFX_CACHE_DEBUG", false))
      fprintf(stderr, "RADISH_GFX_CACHE stage=%u enabled=%u hit=%u\n",
              stage->stage, cache != VK_NULL_HANDLE, cached);
   if (cached) {
      shader->v = shader->res->variant;
      return rd_gfx_upload(device, shader);
   }
   const struct spirv_to_nir_options spirv_options = {
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_logical,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 16, .min_ssbo_alignment = 4,
   };
   nir_shader *nir = NULL;
   VkResult result = vk_pipeline_shader_stage_to_nir(&device->vk, flags, stage,
      &spirv_options, ir3_get_compiler_options(device->compiler), NULL, &nir);
   if (result != VK_SUCCESS) {
      if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
         fprintf(stderr, "radish: shader to NIR failed (%d)\n", result);
      return result;
   }
   /* ir3_shader_variant::has_no_side_effects is only set for fragment
    * shaders; capture the real property before Radish rewrites memory ops. */
   shader->writes_memory = nir->info.writes_memory;
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* A vertex shader that never writes gl_Position (positions are then
       * undefined) hung the GPU (hangcheck in
       * pipeline.monolithic.no_position.explicit_declarations.basic.multiview.v0):
       * give it one, (0, 0, 0, 1). */
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      if (!(nir->info.outputs_written & VARYING_BIT_POS)) {
         nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));
         nir_variable *pos = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(),
                                                 "radish_default_position");
         pos->data.location = VARYING_SLOT_POS;
         nir_store_var(&b, pos, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
         nir->info.outputs_written |= VARYING_BIT_POS;
      }
   }
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      if (debug_get_option_local_read_prototype())
         shader->res->local_read_input_invalid = !rd_local_read_input_index_valid(nir);
      /* subpassLoad: a texel fetch of the input attachment's view at the
       * fragment's position */
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, rd_lower_subpass_load,
               nir_metadata_control_flow, NULL);
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, rd_lower_view_index, nir_metadata_control_flow, NULL);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir_variable *point_coord = NULL;
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, rd_lower_point_coord,
               nir_metadata_control_flow, &point_coord);
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, rd_lower_fine_derivatives, nir_metadata_all, NULL);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ssbo | nir_var_mem_ubo,
            nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   const nir_lower_tex_options tex_options = { .lower_txp = ~0u };
   NIR_PASS(_, nir, nir_lower_tex, &tex_options);
   NIR_PASS(_, nir, nir_vk_lower_ycbcr_tex, rd_pipeline_ycbcr_conversion, shader->res);
   struct rd_gfx_lower lower = { .ibo = nir->info.stage == MESA_SHADER_FRAGMENT,
                                 .buffer_count = shader->res->buffer_count };
   bool lowered = rd_nir_lower_compute_resources(nir, rd_pipeline_resource, shader->res,
                                                 &shader->res->resource_usage);
   bool buffers = lowered && rd_lower_stage_buffers(nir, shader->res);
   bool fragment = nir->info.stage == MESA_SHADER_FRAGMENT;
   if (!buffers || !rd_nir_lower_buffer_accesses(nir, device->vk.enabled_features.robustBufferAccess,
                                                 !fragment) ||
       (!fragment && (shader->res->resource_usage.image_writes ||
                      shader->res->resource_usage.image_unsupported_vertex)) ||
       shader->res->buffer_count > RD_GFX_MAX_BUFFERS) {
      if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false)) {
         fprintf(stderr, "radish: %s shader refused: resources %d buffers %d images %u buffer count %u\n",
                 mesa_shader_stage_name(nir->info.stage), lowered, buffers,
                 shader->res->resource_usage.image_count, shader->res->buffer_count);
         nir_print_shader(nir, stderr);
      }
      ralloc_free(nir);
      return VK_ERROR_FEATURE_NOT_PRESENT;
   }
   NIR_PASS(_, nir, nir_opt_constant_folding);
   lower.buffer_count = shader->res->buffer_count;
   nir_shader_intrinsics_pass(nir, rd_gfx_lower_buffer, nir_metadata_control_flow, &lower);
   if (lower.failed) {
      if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
         fprintf(stderr, "radish: %s shader refused: buffer access (store, atomic or size)\n",
                 mesa_shader_stage_name(nir->info.stage));
      ralloc_free(nir);
      return VK_ERROR_FEATURE_NOT_PRESENT;
   }
   shader->res->descriptor_count = shader->res->resource_count;
   NIR_PASS(_, nir, nir_opt_dce);
   if (lower.ibo) {
      nir->info.num_ubos = 0;
      nir->info.num_ssbos = shader->res->buffer_count;
   }
   ir3_nir_lower_io_vars_to_temporaries(nir);
   nir_assign_io_var_locations(nir, nir_var_shader_in);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   ir3_nir_lower_io(nir);
   struct ir3_shader_options options = {
      .nir_options.disable_optimizations = flags & VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT,
       .nir_options.a5xx_raw_global_loads = true,
       .nir_options.a5xx_image_size_consts = true,
       .nir_options.a5xx_ssbo_size_consts = true,
      .api_wavesize = IR3_SINGLE_ONLY,
      .real_wavesize = fragment ? rd_fragment_wavesize() : IR3_SINGLE_ONLY,
      .push_consts_type = IR3_PUSH_CONSTS_PER_STAGE,
      .push_consts_dwords = RD_GFX_BUFFER_SIZE_DWORD + RD_GFX_MAX_BUFFERS,
      .const_allocs = {
         .consts[IR3_CONST_ALLOC_PUSH_CONSTS] = { .offset_vec4 = 0, .size_vec4 = RD_GFX_CONST_VEC4 },
         .max_const_offset_vec4 = RD_GFX_CONST_VEC4,
      },
   };
   ir3_finalize_nir(device->compiler, &options.nir_options, nir);
   /* derivatives and implicit-LOD sampling need quad helper invocations
    * (SP_FS_CTRL_REG0.PIXLODENABLE): gather the info from the final NIR */
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   struct ir3_shader *ir3 = ir3_shader_from_nir(device->compiler, nir, &options);
   if (!ir3) {
      ralloc_free(nir);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   struct ir3_shader_key key = {0};
   shader->v = ir3_shader_create_variant(ir3, &key, false);
   ir3_shader_destroy(ir3);
   if (!shader->v)
      return VK_ERROR_UNKNOWN;
   shader->v->shader = NULL;
   shader->res->variant = shader->v;
   result = rd_gfx_upload(device, shader);
   if (result == VK_SUCCESS)
      rd_pipeline_cache_store(device, shader->res, cache, stage, flags);
   return result;
}

void
rd_gfx_pipeline_destroy(struct rd_device *device, struct rd_pipeline *pipeline)
{
   struct rd_gfx_pipeline *gfx = pipeline->gfx;
   if (!gfx)
      return;
   /* vs_binning shares v and res with vs; only its BO is independently owned. */
   if (gfx->vs_binning.bo)
      fd_bo_del(gfx->vs_binning.bo);
   struct rd_gfx_shader *shaders[] = { &gfx->vs, &gfx->fs };
   for (unsigned i = 0; i < ARRAY_SIZE(shaders); i++) {
      if (shaders[i]->bo)
         fd_bo_del(shaders[i]->bo);
      if (shaders[i]->v)
         ralloc_free(shaders[i]->v);
      vk_free(&device->vk.alloc, shaders[i]->res);
   }
   vk_free(&device->vk.alloc, gfx);
   pipeline->gfx = NULL;
}



static bool
rd_vertex_input_valid(const VkPipelineVertexInputStateCreateInfo *vi)
{
   if (!vi)
      return true;
   if (vk_find_struct_const(vi->pNext, PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT))
      return false;
   if (vi->vertexBindingDescriptionCount > RD_MAX_VERTEX_BINDINGS ||
       vi->vertexAttributeDescriptionCount > RD_MAX_VERTEX_ATTRIBUTES ||
       (vi->vertexBindingDescriptionCount && !vi->pVertexBindingDescriptions) ||
       (vi->vertexAttributeDescriptionCount && !vi->pVertexAttributeDescriptions))
      return false;
   uint32_t declared = 0;
   for (uint32_t i = 0; i < vi->vertexBindingDescriptionCount; i++) {
      const VkVertexInputBindingDescription *binding = &vi->pVertexBindingDescriptions[i];
      if (binding->binding >= RD_MAX_VERTEX_BINDINGS ||
          binding->stride > RD_MAX_VERTEX_BINDING_STRIDE ||
          binding->inputRate > VK_VERTEX_INPUT_RATE_INSTANCE)
         return false;
      declared |= 1u << binding->binding;
   }
   for (uint32_t i = 0; i < vi->vertexAttributeDescriptionCount; i++) {
      const VkVertexInputAttributeDescription *attribute = &vi->pVertexAttributeDescriptions[i];
      if (attribute->location >= RD_MAX_VERTEX_ATTRIBUTES ||
          attribute->binding >= RD_MAX_VERTEX_BINDINGS ||
          attribute->offset > RD_MAX_VERTEX_ATTRIBUTE_OFFSET ||
          !rd_image_required_vertex_buffer(attribute->format) ||
          !(declared & (1u << attribute->binding)))
         return false;
   }
   return true;
}

VkResult
rd_create_graphics_pipeline(struct rd_device *device, VkPipelineCache cache,
                            const VkGraphicsPipelineCreateInfo *info,
                            const VkAllocationCallbacks *allocator, VkPipeline *out)
{
   VK_FROM_HANDLE(vk_pipeline_layout, layout, info->layout);
   struct rd_pipeline *pipeline = vk_object_zalloc(&device->vk, allocator, sizeof(*pipeline),
                                                   VK_OBJECT_TYPE_PIPELINE);
   if (!pipeline)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   pipeline->layout = vk_pipeline_layout_ref(layout);
   struct rd_gfx_pipeline *gfx = vk_zalloc(&device->vk.alloc, sizeof(*gfx), 8,
                                           VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   pipeline->gfx = gfx;
   VkResult result = gfx ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
   if (result == VK_SUCCESS && !rd_vertex_input_valid(info->pVertexInputState))
      result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (result == VK_SUCCESS)
      result = vk_graphics_pipeline_state_fill(&device->vk, &gfx->state, info, NULL, NULL, 0,
                                               &gfx->all, NULL, 0, NULL);
   const VkPipelineShaderStageCreateInfo *vs = NULL, *fs = NULL;
   for (uint32_t i = 0; result == VK_SUCCESS && i < info->stageCount; i++) {
      if (info->pStages[i].stage == VK_SHADER_STAGE_VERTEX_BIT)
         vs = &info->pStages[i];
      else if (info->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
         fs = &info->pStages[i];
      else
         result = VK_ERROR_FEATURE_NOT_PRESENT;
   }
   if (result == VK_SUCCESS && gfx->state.ms &&
       gfx->state.ms->rasterization_samples != VK_SAMPLE_COUNT_1_BIT &&
       gfx->state.ms->rasterization_samples != VK_SAMPLE_COUNT_4_BIT)
      result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (result == VK_SUCCESS && gfx->state.ms &&
       ((gfx->state.ms->sample_shading_enable && gfx->state.ms->rasterization_samples > 1) ||
        gfx->state.ms->alpha_to_one_enable))
      result = VK_ERROR_FEATURE_NOT_PRESENT; /* sampleRateShading, alphaToOne: not advertised */
   /* A pipeline without a fragment shader (depth only) gets an empty one. */
   nir_shader *empty_fs = NULL;
   VkPipelineShaderStageNirCreateInfoMESA empty_nir;
   VkPipelineShaderStageCreateInfo empty_stage;
   if (result == VK_SUCCESS && vs && !fs) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
         ir3_get_compiler_options(device->compiler), "radish-empty-fs");
      empty_fs = b.shader;
      empty_nir = (VkPipelineShaderStageNirCreateInfoMESA) {
         VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = empty_fs };
      empty_stage = (VkPipelineShaderStageCreateInfo) {
         VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &empty_nir,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" };
      fs = &empty_stage;
   }
   if (result == VK_SUCCESS && (!vs || !fs))
      result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (result == VK_SUCCESS)
      result = rd_gfx_compile(device, pipeline, &gfx->vs, cache, vs, info->flags);
   if (result == VK_SUCCESS)
      result = rd_gfx_compile(device, pipeline, &gfx->fs, cache, fs, info->flags);
   if (result == VK_SUCCESS && debug_get_option_gmem_hw_binning())
      rd_gfx_upload_binning_vs(device, gfx);
   ralloc_free(empty_fs);
   if (result == VK_SUCCESS) {
      vk_dynamic_graphics_state_init(&gfx->dynamic);
      vk_dynamic_graphics_state_fill(&gfx->dynamic, &gfx->state);
   }
   if (result != VK_SUCCESS) {
      if (debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
         fprintf(stderr, "radish: graphics pipeline refused (%d): stages %u vs %d fs %d samples %d "
                 "sample shading %d alpha to one %d\n", result, info->stageCount, vs != NULL,
                 fs != NULL, gfx && gfx->state.ms ? gfx->state.ms->rasterization_samples : 0,
                 gfx && gfx->state.ms ? gfx->state.ms->sample_shading_enable : 0,
                 gfx && gfx->state.ms ? gfx->state.ms->alpha_to_one_enable : 0);
      rd_destroy_pipeline_public(device, pipeline, allocator);
      return result;
   }
   *out = rd_pipeline_to_handle(pipeline);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateGraphicsPipelines(VkDevice handle, VkPipelineCache cache, uint32_t count,
   const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *allocator,
   VkPipeline *out)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   if (!debug_get_bool_option("RADISH_GFX_CACHE", true))
      cache = VK_NULL_HANDLE;
   VkResult failure = VK_SUCCESS;
   memset(out, 0, count * sizeof(*out));
   for (uint32_t i = 0; i < count; i++) {
      VkResult result = rd_graphics_enabled() ?
         rd_create_graphics_pipeline(device, cache, &infos[i], allocator, &out[i]) :
         VK_ERROR_FEATURE_NOT_PRESENT;
      if (result != VK_SUCCESS &&
          (failure == VK_SUCCESS || result == VK_ERROR_OUT_OF_HOST_MEMORY))
         failure = result;
   }
   return failure;
}

