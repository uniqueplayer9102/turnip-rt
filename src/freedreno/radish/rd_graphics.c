/*
 * Radish graphics: dynamic rendering in bypass (sysmem) mode, graphics
 * pipelines with ir3 vertex and fragment shaders, and draws.
 *
 * Graphics exists for Vulkan 1.1 conformance; the GPU budget at run time is
 * compute. The register programming follows Freedreno's a5xx Gallium driver
 * (src/gallium/drivers/freedreno/a5xx: fd5_emit.c, fd5_gmem.c,
 * fd5_program.c, fd5_draw.c), Copyright © 2016 Rob Clark, MIT.
 *
 * Work flow: vkCmdBeginRendering opens an rd_render recorded as one
 * RD_CMD_RENDER; draws append to it; at submit the whole render instance is
 * emitted into a command ring.
 */
#include "rd_private.h"
#include "rd_graphics_helpers.h"
#include "vk_nir_convert_ycbcr.h"
#include <unistd.h>
#include "rd_format.h"
#include "common/fd5_hw.h"
#include "common/freedreno_common.h"
#include "drm/freedreno_ringbuffer.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"

#define A5XX_MAX_RENDER_TARGETS 8

void rd_destroy_pipeline_public(struct rd_device *device, struct rd_pipeline *pipeline,
                                const VkAllocationCallbacks *allocator);
#include "ir3/ir3_nir.h"
#include "vk_pipeline.h"
#include "vk_render_pass.h"
#include "vk_format.h"
#include "vk_util.h"
#include "util/cache_ops.h"
#include "util/u_debug.h"
#include "util/os_time.h"
#include "util/u_atomic.h"

DEBUG_GET_ONCE_BOOL_OPTION(gmem, "RADISH_GMEM", true)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_hw_binning, "RADISH_GMEM_HW_BINNING", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_hw_binning_consume, "RADISH_GMEM_HW_BINNING_CONSUME", true)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_hw_binning_debug, "RADISH_GMEM_HW_BINNING_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_cull, "RADISH_GMEM_CULL", true)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_viewport_reuse, "RADISH_GMEM_VIEWPORT_REUSE", true)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_dump, "RADISH_GMEM_DUMP", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_elide_clear_load, "RADISH_GMEM_ELIDE_CLEAR_LOAD", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_damage_tiles, "RADISH_GMEM_DAMAGE_TILES", false)
DEBUG_GET_ONCE_BOOL_OPTION(async_depth_stencil, "RADISH_ASYNC_DEPTH_STENCIL", false)
DEBUG_GET_ONCE_BOOL_OPTION(readonly_bo_tracking, "RADISH_READONLY_BO_TRACKING", false)
DEBUG_GET_ONCE_BOOL_OPTION(gfx_const_reuse, "RADISH_GFX_CONST_REUSE", true)
DEBUG_GET_ONCE_BOOL_OPTION(native_draw_indirect, "RADISH_NATIVE_DRAW_INDIRECT", false)
DEBUG_GET_ONCE_BOOL_OPTION(draw_indirect_debug, "RADISH_DRAW_INDIRECT_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(render_gpu_timing, "RADISH_RENDER_GPU_TIMING", false)
DEBUG_GET_ONCE_BOOL_OPTION(render_gpu_detail, "RADISH_RENDER_GPU_DETAIL", false)
DEBUG_GET_ONCE_BOOL_OPTION(query_free_render, "RADISH_QUERY_FREE_RENDER", true)
DEBUG_GET_ONCE_BOOL_OPTION(no_coverage_pass, "RADISH_NO_COVERAGE_PASS", false)
DEBUG_GET_ONCE_BOOL_OPTION(render_query_debug, "RADISH_RENDER_QUERY_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(debug_queries, "RADISH_DEBUG_QUERIES", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_conversion_pass, "RADISH_GMEM_CONVERSION_PASS", false)
DEBUG_GET_ONCE_BOOL_OPTION(gmem_fp16_subpass, "RADISH_GMEM_FP16_SUBPASS", false)
/* Validation scaffolding only; this does not expose dynamic rendering local
 * read, nor relax any existing GMEM eligibility checks. Requires the FP16
 * subpass flag as well. Hardware validation remains outstanding. */
DEBUG_GET_ONCE_BOOL_OPTION(local_read_prototype, "RADISH_LOCAL_READ_PROTOTYPE", false)
DEBUG_GET_ONCE_NUM_OPTION(gmem_stop, "RADISH_GMEM_STOP", -1)
DEBUG_GET_ONCE_NUM_OPTION(gmem_min_draws, "RADISH_GMEM_MIN_DRAWS", 4)
DEBUG_GET_ONCE_NUM_OPTION(gmem_fp16_bin_w, "RADISH_GMEM_FP16_BIN_W", 0)
DEBUG_GET_ONCE_NUM_OPTION(gmem_fp16_bin_h, "RADISH_GMEM_FP16_BIN_H", 0)
DEBUG_GET_ONCE_BOOL_OPTION(descriptor_arena, "RADISH_DESCRIPTOR_ARENA", true)
DEBUG_GET_ONCE_BOOL_OPTION(draw_descriptor_cache, "RADISH_DRAW_DESCRIPTOR_CACHE", true)
DEBUG_GET_ONCE_BOOL_OPTION(gfx_push_ranges, "RADISH_GFX_PUSH_RANGES", true)

enum ir3_wavesize_option
rd_fragment_wavesize(void)
{
   const char *value = getenv("RADISH_FS_WAVESIZE");
   if (value && !strcmp(value, "double"))
      return IR3_DOUBLE_ONLY;
   if (value && !strcmp(value, "any"))
      return IR3_SINGLE_OR_DOUBLE;
   return IR3_SINGLE_ONLY;
}

/* The queue family has VK_QUEUE_GRAPHICS_BIT and graphics pipelines are
 * accepted unless RADISH_GRAPHICS=0. */
bool
rd_graphics_enabled(void)
{
   return debug_get_bool_option("RADISH_GRAPHICS", true);
}

bool
rd_gmem_fp16_subpass_enabled(void)
{
   return debug_get_option_gmem_fp16_subpass();
}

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
#define RD_GFX_PUSH_DWORDS RD_MAX_PUSH_CONSTANTS_DWORDS
/* One vec4 after the buffer addresses: x = view index, yz = input tile origin. */
#define RD_GFX_VIEW_DWORD (RD_GFX_PUSH_DWORDS + 2 * RD_GFX_MAX_BUFFERS)
#define RD_GFX_BUFFER_SIZE_DWORD (RD_GFX_VIEW_DWORD + 4)
#define RD_GFX_CONST_VEC4 ((RD_GFX_BUFFER_SIZE_DWORD + RD_GFX_MAX_BUFFERS) / 4)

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

static VkResult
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

static bool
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
static bool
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

static bool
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

static bool rd_render_add_clear(struct rd_command_buffer *command, struct rd_render *render,
                                VkRect2D rect, int color, VkImageAspectFlags aspects,
                                VkClearValue value, uint32_t layer_first, uint32_t layer_count);

static bool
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

static bool
rd_local_read_draw_count_valid(unsigned producer, unsigned consumer, bool prototype)
{
   /* Replay the entire producer IB, not independently culled draw segments:
    * later draws may depend on cached program state from earlier draws.
    * Keep a bounded stack allocation and the legacy limit when disabled. */
   return producer && producer <= (prototype ? 64 : 16) && consumer == 1;
}

static void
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

static bool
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

VKAPI_ATTR void VKAPI_CALL
rd_CmdBeginRendering(VkCommandBuffer handle, const VkRenderingInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   if (command->render || info->colorAttachmentCount > RD_MAX_RTS ||
       (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   const struct vk_properties *limits = &command->vk.base.device->physical->properties;
   uint32_t layers = info->viewMask ? util_last_bit(info->viewMask) : info->layerCount;
   if (!layers || info->layerCount > limits->maxFramebufferLayers ||
       (info->viewMask && layers > limits->maxMultiviewViewCount) ||
       !rd_area_fits(info->renderArea, limits->maxFramebufferWidth, limits->maxFramebufferHeight) ||
       (info->colorAttachmentCount && !info->pColorAttachments)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_render *render = vk_zalloc(&command->vk.pool->alloc, sizeof(*render), 8,
                                        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!render) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   util_dynarray_init(&render->draws, NULL);
   render->descriptor_arena = debug_get_option_descriptor_arena();
   render->area = info->renderArea;
   render->layers = info->viewMask ? 1 : layers;
   render->view_mask = info->viewMask;
   render->color_count = info->colorAttachmentCount;
   render->samples = 1;
   for (uint32_t i = 0; i < render->color_count; i++) {
      if (!rd_render_attachment(&render->color[i], &info->pColorAttachments[i], render->area, layers))
         goto invalid_attachment;
      if (render->color[i].view)
         render->samples = MAX2(render->samples, render->color[i].view->vk.image->samples);
   }
   if (!rd_render_attachment(&render->depth, info->pDepthAttachment, render->area, layers) ||
       !rd_render_attachment(&render->stencil, info->pStencilAttachment, render->area, layers))
      goto invalid_attachment;
   if (render->depth.view)
      render->samples = MAX2(render->samples, render->depth.view->vk.image->samples);
   if (render->stencil.view)
      render->samples = MAX2(render->samples, render->stencil.view->vk.image->samples);
   /* Tag after the view/enums have been copied. The runtime-only flag avoids
    * mistaking an application's dynamic render inside a pass for lowering. */
   if ((info->flags & VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR) &&
       !rd_render_pass_none(render, command->vk.render_pass, command->vk.subpass_idx))
      goto invalid_attachment;
   if ((info->flags & VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR) &&
       rd_gmem_fp16_subpass_enabled())
      rd_gmem_tag_subpass(render, &command->vk);
   if (debug_get_option_local_read_prototype() && render->gmem_subpass_role != RD_GMEM_SUBPASS_NONE) {
      const struct vk_render_pass *pass = command->vk.render_pass;
      const struct vk_subpass *src = &pass->subpasses[0], *dst = &pass->subpasses[1];
      /* InputAttachmentIndex 0 selects the producer, whereas output location
       * 0 selects the other image. Unsupported layouts fall back to sysmem. */
      if (!rd_local_read_pattern_valid(src->color_attachments[0].layout,
                                      dst->input_attachments[0].layout,
                                      dst->color_attachments[0].layout, 0, 0))
         render->gmem_subpass_role = RD_GMEM_SUBPASS_NONE;
   }
   struct rd_command *recorded = rd_command_append(command, RD_CMD_RENDER);
   if (!recorded) {
      rd_render_free(command, render);
      return;
   }
   recorded->render = render;
   command->render = render;
   /* load-op clears: internal clear draws at the start of the render */
   for (uint32_t i = 0; i < render->color_count; i++) {
      if (render->color[i].view && render->color[i].load == VK_ATTACHMENT_LOAD_OP_CLEAR &&
          !rd_render_add_clear(command, render, render->area, i, 0, render->color[i].clear,
                               0, render->layers))
         return;
   }
   VkImageAspectFlags ds_aspects = 0;
   VkClearValue ds_value = {0};
   if (render->depth.view && render->depth.load == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      ds_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
      ds_value.depthStencil.depth = render->depth.clear.depthStencil.depth;
   }
   if (render->stencil.view && render->stencil.load == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      ds_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
      ds_value.depthStencil.stencil = render->stencil.clear.depthStencil.stencil;
   }
   if (ds_aspects &&
       !rd_render_add_clear(command, render, render->area, -1, ds_aspects, ds_value,
                            0, render->layers))
      return;
   render->load_clear_pending = render->draws.size != 0;
   return;

invalid_attachment:
   rd_render_free(command, render);
   rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdEndRendering(VkCommandBuffer handle)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   rd_invalidate_draw_descriptor_cache(command);
   command->render = NULL;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindVertexBuffers2(VkCommandBuffer handle, uint32_t first, uint32_t count,
                         const VkBuffer *buffers, const VkDeviceSize *offsets,
                         const VkDeviceSize *sizes, const VkDeviceSize *strides)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if ((count && (!buffers || !offsets)) ||
       first > RD_MAX_VERTEX_BINDINGS || count > RD_MAX_VERTEX_BINDINGS - first || strides) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      command->vertex_buffers[first + i] = rd_buffer_from_handle(buffers[i]);
      command->vertex_offsets[first + i] = offsets[i];
      command->vertex_sizes[first + i] = sizes ? sizes[i] : VK_WHOLE_SIZE;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindVertexBuffers(VkCommandBuffer handle, uint32_t first, uint32_t count,
                        const VkBuffer *buffers, const VkDeviceSize *offsets)
{
   rd_CmdBindVertexBuffers2(handle, first, count, buffers, offsets, NULL, NULL);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindIndexBuffer(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                      VkIndexType type)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_buffer, indices, buffer);
   if ((type != VK_INDEX_TYPE_UINT16 && type != VK_INDEX_TYPE_UINT32) ||
       !indices || !indices->memory || !(indices->vk.usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ||
       offset >= indices->vk.size || offset % (type == VK_INDEX_TYPE_UINT16 ? 2 : 4)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   command->index_buffer = indices;
   command->index_offset = offset;
   command->index_type = type;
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

static struct rd_render *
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

static bool
rd_draw_uses_input_attachment(const struct rd_draw *draw)
{
   const struct rd_pipeline *stage = draw->pipeline->gfx->fs.res;
   for (uint32_t i = 0; i < stage->resource_count; i++)
      if ((stage->resource_usage.descriptors & (UINT64_C(1) << i)) &&
          stage->resources[i].type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
         return true;
   return false;
}

static struct rd_draw *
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

static bool
rd_render_append_query(struct util_dynarray *queries, const struct rd_render_query *query)
{
   struct rd_render_query *copy = util_dynarray_grow(queries, struct rd_render_query, 1);
   if (!copy)
      return false;
   *copy = *query;
   return true;
}

static bool
rd_render_append_meta_draw(struct util_dynarray *draws, const struct rd_draw *draw)
{
   struct rd_draw *copy = util_dynarray_grow(draws, struct rd_draw, 1);
   if (!copy)
      return false;
   *copy = *draw;
   return true;
}

static bool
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

static struct rd_draw *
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

VKAPI_ATTR void VKAPI_CALL
rd_CmdDraw(VkCommandBuffer handle, uint32_t vertex_count, uint32_t instance_count,
           uint32_t first_vertex, uint32_t first_instance)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!vertex_count || !instance_count)
      return;
   struct rd_draw *draw = rd_record_draw(command, true);
   if (!draw)
      return;
   draw->vertex_count = vertex_count;
   draw->instance_count = instance_count;
   draw->first_vertex = first_vertex;
   draw->first_instance = first_instance;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndexed(VkCommandBuffer handle, uint32_t index_count, uint32_t instance_count,
                  uint32_t first_index, int32_t vertex_offset, uint32_t first_instance)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!index_count || !instance_count)
      return;
   if (!command->index_buffer) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw *draw = rd_record_draw(command, true);
   if (!draw)
      return;
   draw->indexed = true;
   draw->vertex_count = index_count;
   draw->instance_count = instance_count;
   draw->first_index = first_index;
   draw->vertex_offset = vertex_offset;
   draw->first_instance = first_instance;
}

static bool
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

static struct rd_draw *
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

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawMultiEXT(VkCommandBuffer handle, uint32_t draw_count,
                  const VkMultiDrawInfoEXT *vertex_info, uint32_t instance_count,
                  uint32_t first_instance, uint32_t stride)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!draw_count || !instance_count)
      return;
   if (!vertex_info || !rd_multi_draw_args_valid(draw_count, stride, sizeof(*vertex_info))) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw state;
   bool initialized = false;
   uint32_t i = 0;
   vk_foreach_multi_draw(info, i, vertex_info, draw_count, stride) {
      if (!info->vertexCount)
         continue;
      struct rd_draw *draw = rd_record_multi_draw(command, &state, &initialized);
      if (!draw)
         return;
      draw->vertex_count = info->vertexCount;
      draw->instance_count = instance_count;
      draw->first_vertex = info->firstVertex;
      draw->first_instance = first_instance;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawMultiIndexedEXT(VkCommandBuffer handle, uint32_t draw_count,
                         const VkMultiDrawIndexedInfoEXT *index_info,
                         uint32_t instance_count, uint32_t first_instance,
                         uint32_t stride, const int32_t *vertex_offset)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!draw_count || !instance_count)
      return;
   if (!index_info || !rd_multi_draw_args_valid(draw_count, stride, sizeof(*index_info))) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw state;
   bool initialized = false;
   uint32_t i = 0;
   vk_foreach_multi_draw_indexed(info, i, index_info, draw_count, stride) {
      if (!info->indexCount)
         continue;
      if (!command->index_buffer) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_draw *draw = rd_record_multi_draw(command, &state, &initialized);
      if (!draw)
         return;
      draw->indexed = true;
      draw->vertex_count = info->indexCount;
      draw->instance_count = instance_count;
      draw->first_index = info->firstIndex;
      draw->vertex_offset = vertex_offset ? *vertex_offset : info->vertexOffset;
      draw->first_instance = first_instance;
   }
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

static void
rd_record_indirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                   uint32_t count, uint32_t stride, bool indexed)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_buffer, indirect, buffer);
   const VkDeviceSize command_size = indexed ? sizeof(VkDrawIndexedIndirectCommand) :
                                              sizeof(VkDrawIndirectCommand);
   if ((indexed && count && !command->index_buffer) || !indirect || !indirect->memory ||
       !(indirect->vk.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) ||
       !rd_indirect_range_valid(indirect->vk.size, offset, count, stride, command_size)) {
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
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                   uint32_t count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, count, stride, false);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndexedIndirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                          uint32_t count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, count, stride, true);
}

/* --- emission ------------------------------------------------------------- */

static void
rd_event(struct fd_ringbuffer *ring, struct rd_device *device, enum vgt_event_type evt,
         bool timestamp)
{
   OUT_PKT7(ring, CP_EVENT_WRITE, timestamp ? 4 : 1);
   OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(evt));
   if (timestamp) {
      OUT_RELOC(ring, device->control, 64, 0, 0);
      OUT_RING(ring, 0);
   }
}

static void
rd_gfx_restore(struct fd_ringbuffer *ring, struct rd_device *device)
{
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BYPASS));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);

   OUT_PKT4(ring, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0x00000012);
   OUT_WFI5(ring);

   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, 0xfffff);
   OUT_PKT4(ring, REG_A5XX_PC_RESTART_INDEX, 1);
   OUT_RING(ring, 0xffffffff);
   OUT_PKT4(ring, REG_A5XX_PC_RASTER_CNTL, 1);
   OUT_RING(ring, 0x00000012);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POINT_MINMAX, 2);
   OUT_RING(ring, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
   OUT_RING(ring, A5XX_GRAS_SU_POINT_SIZE(0.5f));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_VS_CONFIG_MAX_CONST, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_FS_CONFIG_MAX_CONST, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E292, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000044);
   OUT_PKT4(ring, REG_A5XX_RB_DBG_ECO_CNTL, 1);
   OUT_RING(ring, rd_rb_debug_eco_cntl(device));
   OUT_PKT4(ring, REG_A5XX_VFD_MODE_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001f);
   OUT_PKT4(ring, REG_A5XX_SP_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001e);
   OUT_PKT4(ring, REG_A5XX_SP_DBG_ECO_CNTL, 1);
   OUT_RING(ring, 0x40000800);
   OUT_PKT4(ring, REG_A5XX_TPL1_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000544);
   OUT_PKT4(ring, REG_A5XX_HLSQ_TIMEOUT_THRESHOLD_0, 2);
   OUT_RING(ring, 0x00000080);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_DBG_ECO_CNTL, 1);
   OUT_RING(ring, 0x00000400);
   OUT_PKT4(ring, REG_A5XX_HLSQ_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000001);
   OUT_PKT4(ring, REG_A5XX_VPC_MODE_CNTL, 1);
   OUT_RING(ring, 0);

   OUT_PKT7(ring, CP_SET_DRAW_STATE, 3);
   OUT_RING(ring, CP_SET_DRAW_STATE__0_COUNT(0) | CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS |
                  CP_SET_DRAW_STATE__0_GROUP_ID(0));
   OUT_RING(ring, CP_SET_DRAW_STATE__1_ADDR_LO(0));
   OUT_RING(ring, CP_SET_DRAW_STATE__2_ADDR_HI(0));

   OUT_PKT4(ring, REG_A5XX_GRAS_SC_BIN_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_FS_PRIMITIVEID_CNTL, 1);
   OUT_RING(ring, 0x000000ff);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_OVERRIDE, 1);
   OUT_RING(ring, A5XX_VPC_SO_OVERRIDE_SO_DISABLE);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_BASE(0), 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_FLUSH_BASE(0), 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_GS_PARAM, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_HS_PARAM, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_TP_FS_ROTATION_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E004, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_LAYERED, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUF_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(0), 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_GS_LAYERED, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5AB, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5C2, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_BASE(1), 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(1), 6);
   for (unsigned i = 0; i < 6; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(2), 6);
   for (unsigned i = 0; i < 6; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(3), 3);
   for (unsigned i = 0; i < 3; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5DB, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_HS_CTRL_REG0, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_GS_CTRL_REG0, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_VS_TEX_COUNT, 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_FS_TEX_COUNT, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   static const uint32_t unknown[] = {
      REG_A5XX_UNKNOWN_E7C0, REG_A5XX_UNKNOWN_E7C5, REG_A5XX_UNKNOWN_E7CA,
      REG_A5XX_UNKNOWN_E7CF, REG_A5XX_UNKNOWN_E7D4, REG_A5XX_UNKNOWN_E7D9,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(unknown); i++) {
      OUT_PKT4(ring, unknown[i], 3);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
   }
   OUT_PKT4(ring, REG_A5XX_RB_CLEAR_CNTL, 1);
   OUT_RING(ring, 0);
}

/* Depth (D16, D32F, D24S8 with its interleaved stencil) and a stencil-only
 * S8 buffer (as a separate stencil). */
static void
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
rd_gfx_shader_obj(struct fd_ringbuffer *ring, const struct rd_gfx_shader *s, uint32_t reg)
{
   OUT_PKT4(ring, reg, 6);
   OUT_RELOC(ring, s->bo, 0, 0, 0);
   OUT_RING(ring, 0); /* PVT_MEM_PARAM: no private memory */
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
}

static void
rd_gfx_load_shader(struct fd_ringbuffer *ring, const struct rd_gfx_shader *s,
                   enum a4xx_state_block sb, unsigned instrlen)
{
   OUT_PKT7(ring, CP_LOAD_STATE4, 3);
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(0) | CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) | CP_LOAD_STATE4_0_NUM_UNIT(instrlen));
   OUT_RELOC(ring, s->bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER), 0);
}

static inline uint32_t
rd_next_regid(uint32_t reg, uint32_t increment)
{
   return VALIDREG(reg) ? reg + increment : regid(63, 0);
}

/* fd5_program_emit for VS + FS. Returns the VPC stride (max_loc). */
static unsigned
rd_gfx_program(struct fd_ringbuffer *ring, const struct rd_gfx_pipeline *gfx, bool binning)
{
   static const struct ir3_shader_variant binning_fs = {0};
   const struct rd_gfx_shader *vshader = binning ? &gfx->vs_binning : &gfx->vs;
   const struct ir3_shader_variant *vs = vshader->v;
   const struct ir3_shader_variant *fs = binning ? &binning_fs : gfx->fs.v;
   /* Both VS passes use the non-binning constant layout. */
   unsigned vs_constlen = gfx->vs.v->constlen / 4, fs_constlen = fs->constlen / 4;
   unsigned vs_instrlen = vs->instrlen, fs_instrlen = fs->instrlen;
   if (vs_instrlen + fs_instrlen > 64) {
      if (fs_instrlen < 64)
         vs_instrlen = 0;
      else if (vs_instrlen < 64)
         fs_instrlen = 0;
      else
         vs_instrlen = fs_instrlen = 0;
   }
   unsigned vs_constoff = 0, fs_constoff = vs_constlen;
   unsigned vs_instroff = 0, fs_instroff = 64 - fs_instrlen;
   enum a3xx_threadsize fssz = fs->info.double_threadsize ? FOUR_QUADS : TWO_QUADS;

   uint32_t pos_regid = ir3_find_output_regid(vs, VARYING_SLOT_POS);
   uint32_t psize_regid = ir3_find_output_regid(vs, VARYING_SLOT_PSIZ);
   uint32_t vertex_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);
   uint32_t instance_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_INSTANCE_ID);
   uint32_t color_regid[8];
   for (unsigned i = 0; i < 8; i++)
      color_regid[i] = fs->color0_mrt ? ir3_find_output_regid(fs, FRAG_RESULT_COLOR) :
                                        ir3_find_output_regid(fs, FRAG_RESULT_DATA0 + i);
   uint32_t samp_id_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_ID);
   uint32_t samp_mask_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_MASK_IN);
   uint32_t face_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRONT_FACE);
   uint32_t coord_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRAG_COORD);
   uint32_t zwcoord_regid = rd_next_regid(coord_regid, 2);
   uint32_t ij_regid[IJ_COUNT];
   for (unsigned i = 0; i < IJ_COUNT; i++)
      ij_regid[i] = ir3_find_sysval_regid(fs, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);

   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CONFIG, 5);
   OUT_RING(ring, A5XX_HLSQ_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                  A5XX_HLSQ_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) | A5XX_HLSQ_VS_CONFIG_ENABLED);
   OUT_RING(ring, binning ? 0 :
                  (A5XX_HLSQ_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                   A5XX_HLSQ_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) | A5XX_HLSQ_FS_CONFIG_ENABLED));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONFIG, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CNTL, 5);
   OUT_RING(ring, A5XX_HLSQ_VS_CNTL_INSTRLEN(vs_instrlen));
   OUT_RING(ring, binning ? 0 :
                  (A5XX_HLSQ_FS_CNTL_INSTRLEN(fs_instrlen) |
                   COND(gfx->fs.v->has_ssbo, A5XX_HLSQ_FS_CNTL_SSBO_ENABLE)));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_VS_CONFIG, 5);
   OUT_RING(ring, A5XX_SP_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                  A5XX_SP_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) | A5XX_SP_VS_CONFIG_ENABLED);
   OUT_RING(ring, binning ? 0 :
                  (A5XX_SP_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                   A5XX_SP_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) | A5XX_SP_FS_CONFIG_ENABLED));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_CS_CONFIG, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CONSTLEN, 2);
   OUT_RING(ring, vs_constlen);
   OUT_RING(ring, vs_instrlen);
   OUT_PKT4(ring, REG_A5XX_HLSQ_FS_CONSTLEN, 2);
   OUT_RING(ring, binning ? 0 : fs_constlen);
   OUT_RING(ring, binning ? 0 : fs_instrlen);
   OUT_PKT4(ring, REG_A5XX_HLSQ_HS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_DS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_GS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);

   OUT_PKT4(ring, REG_A5XX_SP_VS_CTRL_REG0, 1);
   OUT_RING(ring, A5XX_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(vs->info.max_half_reg + 1) |
                  A5XX_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(vs->info.max_reg + 1) |
                  COND(vs_instrlen != 0, A5XX_SP_VS_CTRL_REG0_BUFFER) | 0x2 |
                  A5XX_SP_VS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(vs)) |
                  COND(vs->need_pixlod, A5XX_SP_VS_CTRL_REG0_PIXLODENABLE));

   struct ir3_shader_linkage l = {0};
   ir3_link_shaders(&l, vs, fs, true);
   OUT_PKT4(ring, REG_A5XX_VPC_VAR_DISABLE(0), 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, ~l.varmask[i]);
   uint8_t pos_loc = l.max_loc, psize_loc = ~0;
   if (VALIDREG(pos_regid))
      ir3_link_add(&l, VARYING_SLOT_POS, pos_regid, 0xf, l.max_loc);
   if (VALIDREG(psize_regid)) {
      psize_loc = l.max_loc;
      ir3_link_add(&l, VARYING_SLOT_PSIZ, psize_regid, 0x1, l.max_loc);
   }
   for (unsigned i = 0, j = 0; i < 16 && j < l.cnt; i++) {
      uint32_t reg = A5XX_SP_VS_OUT_REG_A_REGID(l.var[j].regid) |
                     A5XX_SP_VS_OUT_REG_A_COMPMASK(l.var[j].compmask);
      j++;
      reg |= A5XX_SP_VS_OUT_REG_B_REGID(l.var[j].regid) |
             A5XX_SP_VS_OUT_REG_B_COMPMASK(l.var[j].compmask);
      j++;
      OUT_PKT4(ring, REG_A5XX_SP_VS_OUT_REG(i), 1);
      OUT_RING(ring, reg);
   }
   for (unsigned i = 0, j = 0; i < 8 && j < l.cnt; i++) {
      uint32_t reg = A5XX_SP_VS_VPC_DST_REG_OUTLOC0(l.var[j].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC1(l.var[j + 1].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC2(l.var[j + 2].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC3(l.var[j + 3].loc);
      j += 4;
      OUT_PKT4(ring, REG_A5XX_SP_VS_VPC_DST_REG(i), 1);
      OUT_RING(ring, reg);
   }
   rd_gfx_shader_obj(ring, vshader, REG_A5XX_SP_VS_OBJ_START);
   if (vs_instrlen)
      rd_gfx_load_shader(ring, vshader, SB4_VS_SHADER, vs_instrlen);

   OUT_PKT4(ring, REG_A5XX_PC_PRIM_VTX_CNTL, 1);
   OUT_RING(ring, COND(vs->writes_psize, A5XX_PC_PRIM_VTX_CNTL_PSIZE));
   OUT_PKT4(ring, REG_A5XX_SP_PRIMITIVE_CNTL, 1);
   OUT_RING(ring, A5XX_SP_PRIMITIVE_CNTL_VSOUT(l.cnt));
   OUT_PKT4(ring, REG_A5XX_VPC_CNTL_0, 1);
   OUT_RING(ring, A5XX_VPC_CNTL_0_STRIDE_IN_VPC(l.max_loc) |
                  COND(fs->total_in > 0, A5XX_VPC_CNTL_0_VARYING) | 0x10000);

   if (binning) {
      OUT_PKT4(ring, REG_A5XX_SP_FS_OBJ_START, 6);
      for (unsigned i = 0; i < 6; i++)
         OUT_RING(ring, 0);
   } else {
      rd_gfx_shader_obj(ring, &gfx->fs, REG_A5XX_SP_FS_OBJ_START);
   }
   OUT_PKT4(ring, REG_A5XX_HLSQ_CONTROL_0_REG, 5);
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(fssz) |
                  A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(TWO_QUADS) | 0x00000880));
   OUT_RING(ring, binning ? 0 : A5XX_HLSQ_CONTROL_1_REG_PRIMALLOCTHRESHOLD(63));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_2_REG_FACEREGID(face_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_SAMPLEID(samp_id_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_SAMPLEMASK(samp_mask_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_CENTERRHW(ij_regid[IJ_PERSP_CENTER_RHW])));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_PIXEL(ij_regid[IJ_PERSP_PIXEL]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_PIXEL(ij_regid[IJ_LINEAR_PIXEL]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_CENTROID(ij_regid[IJ_PERSP_CENTROID]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_CENTROID(ij_regid[IJ_LINEAR_CENTROID])));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_4_REG_XYCOORDREGID(coord_regid) |
                  A5XX_HLSQ_CONTROL_4_REG_ZWCOORDREGID(zwcoord_regid) |
                  A5XX_HLSQ_CONTROL_4_REG_IJ_PERSP_SAMPLE(ij_regid[IJ_PERSP_SAMPLE]) |
                  A5XX_HLSQ_CONTROL_4_REG_IJ_LINEAR_SAMPLE(ij_regid[IJ_LINEAR_SAMPLE])));
   OUT_PKT4(ring, REG_A5XX_SP_FS_CTRL_REG0, 1);
   OUT_RING(ring, binning ? 0 : (COND(fs->total_in > 0, A5XX_SP_FS_CTRL_REG0_VARYING) | 0x40002 |
                  COND(fs_instrlen != 0, A5XX_SP_FS_CTRL_REG0_BUFFER) |
                  A5XX_SP_FS_CTRL_REG0_THREADSIZE(fssz) |
                  A5XX_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(fs->info.max_half_reg + 1) |
                  A5XX_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(fs->info.max_reg + 1) |
                  A5XX_SP_FS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(fs)) |
                  COND(fs->need_pixlod || fs->need_full_quad, A5XX_SP_FS_CTRL_REG0_PIXLODENABLE)));
   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x020fffff);
   OUT_PKT4(ring, REG_A5XX_VPC_GS_SIV_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x0000ffff);
   OUT_PKT4(ring, REG_A5XX_SP_SP_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x00000010);

   uint32_t ij_bits = 0, rb_ij_bits = 0;
   static const uint32_t gras_ij[IJ_COUNT] = {
      [IJ_PERSP_PIXEL] = A5XX_GRAS_CNTL_IJ_PERSP_PIXEL,
      [IJ_PERSP_SAMPLE] = A5XX_GRAS_CNTL_IJ_PERSP_SAMPLE,
      [IJ_PERSP_CENTROID] = A5XX_GRAS_CNTL_IJ_PERSP_CENTROID,
      [IJ_PERSP_CENTER_RHW] = A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_PIXEL] = A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_CENTROID] = A5XX_GRAS_CNTL_IJ_LINEAR_CENTROID,
      [IJ_LINEAR_SAMPLE] = A5XX_GRAS_CNTL_IJ_LINEAR_SAMPLE,
   };
   static const uint32_t rb_ij[IJ_COUNT] = {
      [IJ_PERSP_PIXEL] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_PIXEL,
      [IJ_PERSP_SAMPLE] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_SAMPLE,
      [IJ_PERSP_CENTROID] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_CENTROID,
      [IJ_PERSP_CENTER_RHW] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_PIXEL] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_CENTROID] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_CENTROID,
      [IJ_LINEAR_SAMPLE] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_SAMPLE,
   };
   for (unsigned i = 0; i < IJ_COUNT; i++) {
      if (VALIDREG(ij_regid[i])) {
         ij_bits |= gras_ij[i];
         rb_ij_bits |= rb_ij[i];
      }
   }
   if (!binning && fs->fragcoord_compmask) {
      ij_bits |= A5XX_GRAS_CNTL_COORD_MASK(fs->fragcoord_compmask) | A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL;
      rb_ij_bits |= A5XX_RB_RENDER_CONTROL0_COORD_MASK(fs->fragcoord_compmask) |
                    A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL;
   }
   if (!binning && fs->frag_face) {
      ij_bits |= A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL;
      rb_ij_bits |= A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL;
   }
   if (binning)
      ij_bits = rb_ij_bits = 0;
   OUT_PKT4(ring, REG_A5XX_GRAS_CNTL, 1);
   OUT_RING(ring, ij_bits);
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_CONTROL0, 2);
   OUT_RING(ring, rb_ij_bits);
   OUT_RING(ring, binning ? 0 : (COND(VALIDREG(samp_mask_regid), A5XX_RB_RENDER_CONTROL1_SAMPLEMASK) |
                  COND(fs->frag_face, A5XX_RB_RENDER_CONTROL1_FACENESS) |
                  COND(VALIDREG(samp_id_regid), A5XX_RB_RENDER_CONTROL1_SAMPLEID) |
                  COND(VALIDREG(ij_regid[IJ_PERSP_CENTER_RHW]), A5XX_RB_RENDER_CONTROL1_CENTERRHW) |
                  COND(fs->sample_shading, A5XX_RB_RENDER_CONTROL1_SAMPLEMODE(3))));
   OUT_PKT4(ring, REG_A5XX_SP_FS_OUTPUT_REG(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, binning ? 0 :
                     (A5XX_SP_FS_OUTPUT_REG_REGID(color_regid[i]) |
                      COND(color_regid[i] & HALF_REG_ID, A5XX_SP_FS_OUTPUT_REG_HALF_PRECISION)));
   OUT_PKT4(ring, REG_A5XX_VPC_PACK, 1);
   OUT_RING(ring, A5XX_VPC_PACK_NUMNONPOSVAR(pos_loc) | A5XX_VPC_PACK_PSIZELOC(psize_loc));

   uint32_t vinterp[8] = {0}, vpsrepl[8] = {0};
   for (int j = -1; (j = ir3_next_varying(fs, j)) < (int)fs->inputs_count;) {
      unsigned compmask = fs->inputs[j].compmask;
      uint32_t loc = fs->inputs[j].inloc;
      if (fs->inputs[j].slot == VARYING_SLOT_PNTC) {
         /* gl_PointCoord: S and T replaced by the point sprite coordinate
          * (upper-left origin, as Vulkan wants: '01' S, '10' T), z = 0, w = 1 */
         if (compmask & 0x1) {
            vpsrepl[loc / 16] |= 0x1 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x2) {
            vpsrepl[loc / 16] |= 0x2 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x4) {
            vinterp[loc / 16] |= 0x2 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x8)
            vinterp[loc / 16] |= 0x3 << ((loc % 16) * 2);
         continue;
      }
      if (fs->inputs[j].flat) {
         for (unsigned i = 0; i < 4; i++) {
            if (compmask & (1 << i)) {
               vinterp[loc / 16] |= 1 << ((loc % 16) * 2);
               loc++;
            }
         }
      }
   }
   if (binning) {
      memset(vinterp, 0, sizeof(vinterp));
      memset(vpsrepl, 0, sizeof(vpsrepl));
   }
   OUT_PKT4(ring, REG_A5XX_VPC_VARYING_INTERP_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, vinterp[i]);
   OUT_PKT4(ring, REG_A5XX_VPC_VARYING_PS_REPL_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, vpsrepl[i]);
   OUT_PKT4(ring, REG_A5XX_GRAS_VS_CL_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_CLIP_CNTL, 1);
   OUT_RING(ring, A5XX_VPC_CLIP_CNTL_CLIP_DIST_03_LOC(0xff) |
                  A5XX_VPC_CLIP_CNTL_CLIP_DIST_47_LOC(0xff));
   OUT_PKT4(ring, REG_A5XX_PC_CLIP_CNTL, 1);
   OUT_RING(ring, 0);
   if (fs_instrlen)
      rd_gfx_load_shader(ring, &gfx->fs, SB4_FS_SHADER, fs_instrlen);
   OUT_PKT4(ring, REG_A5XX_VFD_CONTROL_1, 5);
   OUT_RING(ring, A5XX_VFD_CONTROL_1_REGID4VTX(vertex_regid) |
                  A5XX_VFD_CONTROL_1_REGID4INST(instance_regid) | 0xfc0000);
   OUT_RING(ring, 0x0000fcfc);
   OUT_RING(ring, 0x0000fcfc);
   OUT_RING(ring, 0x000000fc);
   OUT_RING(ring, 0);
   return l.max_loc;
}

static void
rd_gfx_const(struct fd_ringbuffer *ring, enum a4xx_state_block sb, uint32_t constid,
             uint32_t sizedwords, const uint32_t *dwords)
{
   uint32_t align_sz = align(sizedwords, 4);
   OUT_PKT7(ring, CP_LOAD_STATE4, 3 + align_sz);
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(constid / 4) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                  CP_LOAD_STATE4_0_NUM_UNIT(DIV_ROUND_UP(sizedwords, 4)));
   OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
   OUT_RING(ring, 0);
   for (unsigned i = 0; i < sizedwords; i++)
      OUT_RING(ring, dwords[i]);
   for (unsigned i = sizedwords; i < align_sz; i++)
      OUT_RING(ring, 0);
}

static void
rd_gfx_emit_push(struct fd_ringbuffer *ring, enum a4xx_state_block sb,
                 const struct rd_gfx_shader *shader, unsigned constlen, const uint32_t *push)
{
   unsigned first = shader->push_first;
   unsigned end = MIN2(shader->push_end, constlen);
   if (end > first)
      rd_gfx_const(ring, sb, first, end - first, push + first);
}

static void
rd_gfx_consts(struct fd_ringbuffer *ring, struct rd_device *device,
              const struct rd_gfx_shader *shader, enum a4xx_state_block sb,
              const struct rd_draw *draw, const struct rd_descriptor *descriptors,
               int32_t vertex_base, uint32_t view_index, bool load_view, bool load_static)
{
   const struct ir3_shader_variant *v = shader->v;
   const struct ir3_const_state *state = ir3_const_state(v);
   unsigned constlen = v->constlen * 4;
   /* push constants */
   rd_gfx_emit_push(ring, sb, shader, constlen, draw->push);
   if (load_view && RD_GFX_VIEW_DWORD < constlen) {
      const uint32_t view[4] = { view_index };
      rd_gfx_const(ring, sb, RD_GFX_VIEW_DWORD, 4, view);
   }
   /* buffer addresses, two dwords each */
   const struct rd_pipeline *res = shader->res;
   if (res->buffer_count && RD_GFX_BUFFER_SIZE_DWORD < constlen) {
      uint32_t sizes[RD_GFX_MAX_BUFFERS] = {0};
      for (unsigned i = 0; i < res->buffer_count; i++) {
         const struct rd_descriptor *descriptor = &descriptors[res->buffer_descriptors[i]];
         sizes[i] = descriptor->buffer ? descriptor->range : 0;
      }
      rd_gfx_const(ring, sb, RD_GFX_BUFFER_SIZE_DWORD, res->buffer_count, sizes);
   }
   if (res->buffer_count && RD_GFX_PUSH_DWORDS < constlen) {
      unsigned count = res->buffer_count;
      unsigned dwords = align(2 * count, 4);
      OUT_PKT7(ring, CP_LOAD_STATE4, 3 + dwords);
      OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(RD_GFX_PUSH_DWORDS / 4) |
                     CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) | CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                     CP_LOAD_STATE4_0_NUM_UNIT(dwords / 4));
      OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
      OUT_RING(ring, 0);
      for (unsigned i = 0; i < count; i++) {
         const struct rd_descriptor *d = &descriptors[res->buffer_descriptors[i]];
         if (d->buffer && d->buffer->memory)
            OUT_RELOC(ring, d->buffer->memory->bo, d->buffer->offset + d->offset, 0, 0);
         else
            OUT_RELOC(ring, device->control, 0, 0, 0);
      }
      for (unsigned i = 2 * count; i < dwords; i++)
         OUT_RING(ring, 0);
   }
   /* constant data (e.g. dynamically indexed constant arrays) */
   if (load_static && v->constant_data_size) {
      if (ir3_const_can_upload(&state->allocs, IR3_CONST_ALLOC_UBO_PTRS, v->constlen)) {
         unsigned base = state->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4;
         unsigned count = align(state->num_ubos, 2);
         OUT_PKT7(ring, CP_LOAD_STATE4, 3 + 2 * count);
         OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                        CP_LOAD_STATE4_0_STATE_BLOCK(sb) | CP_LOAD_STATE4_0_NUM_UNIT(count / 2));
         OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
         OUT_RING(ring, 0);
         for (unsigned i = 0; i < count; i++) {
            if (i == (unsigned)state->consts_ubo.idx) {
               OUT_RELOC(ring, shader->bo, v->info.constant_data_offset, 0, 0);
            } else {
               OUT_RING(ring, 0);
               OUT_RING(ring, 0);
            }
         }
      }
      for (unsigned i = 0; i < state->ubo_state.num_enabled; i++) {
         const struct ir3_ubo_range *range = &state->ubo_state.range[i];
         if (range->ubo.block != (uint32_t)state->consts_ubo.idx || range->offset >= 16 * v->constlen)
            continue;
         unsigned size = MIN2(range->end - range->start, 16 * v->constlen - range->offset);
         if (size)
            rd_gfx_const(ring, sb, range->offset / 4, size / 4,
                         (const uint32_t *)((const uint8_t *)v->bin +
                                            v->info.constant_data_offset + range->start));
      }
   }
   unsigned base = state->allocs.max_const_offset_vec4 * 4;
   if (load_static && v->imm_state.count && base < constlen)
      rd_gfx_const(ring, sb, base, MIN2(v->imm_state.count, constlen - base),
                   v->imm_state.values);
   if (sb == SB4_VS_SHADER && v->need_driver_params) {
      struct ir3_driver_params_vs params = {
         .vtxid_base = vertex_base,
         .instid_base = draw->first_instance,
         .is_indexed_draw = draw->indexed ? ~0u : 0,
      };
      unsigned dp = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4;
      if (dp < constlen) {
         unsigned size = MIN2(state->num_driver_params, constlen - dp);
         if (size)
            rd_gfx_const(ring, sb, dp, size, (const uint32_t *)&params);
      }
   }
}

static bool
rd_vertex_binding_offset(VkDeviceSize buffer_size, VkDeviceSize binding_offset,
                         uint32_t attribute_offset, VkDeviceSize *offset)
{
   if (binding_offset > buffer_size || attribute_offset > buffer_size - binding_offset)
      return false;
   *offset = binding_offset + attribute_offset;
   return true;
}

static uint32_t
rd_vertex_fetch_size(VkDeviceSize buffer_size, VkDeviceSize binding_offset,
                     uint32_t attribute_offset, VkDeviceSize binding_size)
{
   VkDeviceSize offset;
   if (!rd_vertex_binding_offset(buffer_size, binding_offset, attribute_offset, &offset))
      return 0;
   VkDeviceSize size = buffer_size - offset;
   if (binding_size != VK_WHOLE_SIZE) {
      if (attribute_offset >= binding_size)
         return 0;
      size = MIN2(size, binding_size - attribute_offset);
   }
   return MIN2(size, UINT32_MAX);
}

static void
rd_gfx_vertex_buffers(struct fd_ringbuffer *ring, struct rd_device *device,
                       const struct rd_gfx_pipeline *gfx, const struct rd_draw *draw,
                       const struct ir3_shader_variant *vs)
{
   const struct vk_vertex_input_state *vi = gfx->state.vi;
   unsigned j = 0;
   for (unsigned i = 0; i < vs->inputs_count; i++) {
      if (vs->inputs[i].sysval || !vs->inputs[i].compmask)
         continue;
      unsigned location = vs->inputs[i].slot - VERT_ATTRIB_GENERIC0;
      if (!vi || location >= MESA_VK_MAX_VERTEX_ATTRIBUTES ||
          !(vi->attributes_valid & (1u << location)))
         continue;
      const struct vk_vertex_attribute_state *attr = &vi->attributes[location];
      const struct vk_vertex_binding_state *binding = &vi->bindings[attr->binding];
      enum pipe_format pfmt = vk_format_to_pipe_format(attr->format);
      const struct rd_buffer *buffer = draw->vertex_buffers[attr->binding];
      VkDeviceSize offset = 0;
      uint32_t size = 0;
      OUT_PKT4(ring, REG_A5XX_VFD_FETCH(j), 4);
      if (buffer && buffer->memory &&
          rd_vertex_binding_offset(buffer->vk.size, draw->vertex_offsets[attr->binding],
                                   attr->offset, &offset) && offset < buffer->vk.size) {
          size = rd_vertex_fetch_size(buffer->vk.size, draw->vertex_offsets[attr->binding],
                                      attr->offset, draw->vertex_sizes[attr->binding]);
         OUT_RELOC(ring, buffer->memory->bo, buffer->offset + offset, 0, 0);
      } else {
         OUT_RELOC(ring, device->control, 0, 0, 0);
      }
      OUT_RING(ring, size);
      OUT_RING(ring, binding->stride);

      OUT_PKT4(ring, REG_A5XX_VFD_DECODE(j), 2);
      OUT_RING(ring, A5XX_VFD_DECODE_INSTR_IDX(j) | A5XX_VFD_DECODE_INSTR_FORMAT(rd5_pipe2vtx(pfmt)) |
                     COND(binding->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE,
                          A5XX_VFD_DECODE_INSTR_INSTANCED) |
                     A5XX_VFD_DECODE_INSTR_SWAP(rd5_pipe2swap(pfmt)) | A5XX_VFD_DECODE_INSTR_UNK30 |
                     COND(!util_format_is_pure_integer(pfmt), A5XX_VFD_DECODE_INSTR_FLOAT));
      OUT_RING(ring, MAX2(1, binding->divisor));
      OUT_PKT4(ring, REG_A5XX_VFD_DEST_CNTL(j), 1);
      OUT_RING(ring, A5XX_VFD_DEST_CNTL_INSTR_WRITEMASK(vs->inputs[i].compmask) |
                     A5XX_VFD_DEST_CNTL_INSTR_REGID(vs->inputs[i].regid));
      j++;
   }
   OUT_PKT4(ring, REG_A5XX_VFD_CONTROL_0, 1);
   OUT_RING(ring, A5XX_VFD_CONTROL_0_VTXCNT(j));
}

static enum adreno_rb_blend_factor
rd_blend_factor(VkBlendFactor f)
{
   switch (f) {
   case VK_BLEND_FACTOR_ZERO: return FACTOR_ZERO;
   case VK_BLEND_FACTOR_ONE: return FACTOR_ONE;
   case VK_BLEND_FACTOR_SRC_COLOR: return FACTOR_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return FACTOR_ONE_MINUS_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR: return FACTOR_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return FACTOR_ONE_MINUS_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA: return FACTOR_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return FACTOR_ONE_MINUS_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA: return FACTOR_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return FACTOR_ONE_MINUS_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR: return FACTOR_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return FACTOR_ONE_MINUS_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return FACTOR_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return FACTOR_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR: return FACTOR_SRC1_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return FACTOR_ONE_MINUS_SRC1_COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA: return FACTOR_SRC1_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return FACTOR_ONE_MINUS_SRC1_ALPHA;
   default: return FACTOR_ZERO;
   }
}

static enum a3xx_rb_blend_opcode
rd_blend_op(VkBlendOp op)
{
   switch (op) {
   case VK_BLEND_OP_ADD: return BLEND_DST_PLUS_SRC;
   case VK_BLEND_OP_SUBTRACT: return BLEND_SRC_MINUS_DST;
   case VK_BLEND_OP_REVERSE_SUBTRACT: return BLEND_DST_MINUS_SRC;
   case VK_BLEND_OP_MIN: return BLEND_MIN_DST_SRC;
   case VK_BLEND_OP_MAX: return BLEND_MAX_DST_SRC;
   default: return BLEND_DST_PLUS_SRC;
   }
}

static enum pc_di_primtype
rd_primtype(VkPrimitiveTopology topology)
{
   switch (topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return DI_PT_POINTLIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return DI_PT_LINELIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return DI_PT_LINESTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return DI_PT_TRILIST;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return DI_PT_TRISTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return DI_PT_TRIFAN;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return DI_PT_LINE_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return DI_PT_LINESTRIP_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return DI_PT_TRI_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return DI_PT_TRISTRIP_ADJ;
   default: return DI_PT_TRILIST;
   }
}

struct rd_gfx_program_cache {
   const struct rd_gfx_pipeline *pipeline;
   unsigned max_loc;
   const struct rd_gfx_pipeline *resource_pipeline;
   const struct rd_descriptor *vs_descriptors, *fs_descriptors;
   bool resources_changed;
   bool use_visibility;
};

static bool
rd_gfx_resources_unchanged(const struct rd_gfx_program_cache *cache,
                           const struct rd_gfx_pipeline *gfx,
                           const struct rd_draw *draw, uint32_t gmem_input_slot)
{
   /* GMEM input attachments are tile-specific state, not just descriptors. */
   return cache && gmem_input_slot == UINT32_MAX &&
      cache->resource_pipeline == gfx &&
      cache->vs_descriptors == draw->descriptors[0] &&
      cache->fs_descriptors == draw->descriptors[1];
}

static void
rd_gfx_viewport(struct fd_ringbuffer *ring, const VkViewport *vp)
{
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_VPORT_XOFFSET_0, 6);
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_XOFFSET_0(vp->x + vp->width * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_XSCALE_0(vp->width * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_YOFFSET_0(vp->y + vp->height * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_YSCALE_0(vp->height * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_ZOFFSET_0(vp->minDepth));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_ZSCALE_0(vp->maxDepth - vp->minDepth));
}

static uint32_t
rd_gfx_draw_initiator(const struct rd_draw *draw)
{
   return CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(rd_primtype(draw->pipeline->gfx->dynamic.ia.primitive_topology)) |
          CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY);
}

static void
rd_gfx_draw_auto(struct fd_ringbuffer *ring, const struct rd_draw *draw, bool use_visibility)
{
   OUT_PKT7(ring, CP_DRAW_INDX_OFFSET, 3);
   OUT_RING(ring, rd_gfx_draw_initiator(draw) |
                  (use_visibility ? CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) : 0) |
                  CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX) |
                  CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_32_BIT));
   OUT_RING(ring, draw->instance_count);
   OUT_RING(ring, draw->vertex_count);
}

static bool
rd_native_draw_supported(const struct rd_draw *draw)
{
   const struct rd_buffer *args = draw->indirect;
   VkDeviceSize size = draw->indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
   if (!debug_get_option_native_draw_indirect() || !args || !args->memory || !args->memory->bo ||
       (draw->indirect_offset & 3) || draw->indirect_offset > args->vk.size ||
       size > args->vk.size - draw->indirect_offset || args->offset > UINT32_MAX ||
       draw->indirect_offset > UINT32_MAX - args->offset ||
       size > UINT32_MAX - args->offset - draw->indirect_offset)
      return false;
   if (draw->indexed && (!draw->index_buffer || !draw->index_buffer->memory ||
       !draw->index_buffer->memory->bo || draw->index_offset > draw->index_buffer->vk.size ||
       (draw->index_type != VK_INDEX_TYPE_UINT16 && draw->index_type != VK_INDEX_TYPE_UINT32)))
      return false;
   const struct ir3_shader_variant *v = draw->pipeline->gfx->vs.v;
   if (v->need_driver_params) {
      const struct ir3_const_state *state = ir3_const_state(v);
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
      /* Dwords, not bytes: A5xx's IR3 upload unit is four vec4s. */
      unsigned size = align(state->num_driver_params, 16);
      if (!size || size > sizeof(struct ir3_driver_params_vs) / 4 || (base & 3) ||
          base > v->constlen || size > (v->constlen - base) * 4)
         return false;
   }
   return true;
}

/* Indexed records have firstIndex between the vertex and instance bases.
 * Keep the two record layouts explicit so neither shader nor VFD setup can
 * accidentally consume firstIndex as a vertex base. */
static void
rd_indirect_draw_base_offsets(bool indexed, uint32_t offsets[2])
{
   offsets[0] = indexed ? offsetof(VkDrawIndexedIndirectCommand, vertexOffset) :
                          offsetof(VkDrawIndirectCommand, firstVertex);
   offsets[1] = indexed ? offsetof(VkDrawIndexedIndirectCommand, firstInstance) :
                          offsetof(VkDrawIndirectCommand, firstInstance);
}

static VkResult
rd_gfx_indirect_params(struct rd_device *device, struct fd_ringbuffer *ring,
                        const struct rd_draw *draw)
{
   const struct ir3_shader_variant *v = draw->pipeline->gfx->vs.v;
   VkDeviceSize src = draw->indirect->offset + draw->indirect_offset;
   uint32_t offsets[2];
   rd_indirect_draw_base_offsets(draw->indexed, offsets);
   if (v->need_driver_params) {
      const struct ir3_const_state *state = ir3_const_state(v);
      unsigned count = align(state->num_driver_params, 16);
      struct fd_bo *bo = fd_bo_new(device->fd, sizeof(struct ir3_driver_params_vs), FD_BO_NOMAP,
                                   "radish-indirect-vs-params");
      if (!bo)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      struct ir3_driver_params_vs params = {.is_indexed_draw = draw->indexed ? ~0u : 0};
      const uint32_t *words = (const uint32_t *)&params;
      OUT_PKT7(ring, CP_MEM_WRITE, 2 + sizeof(params) / 4);
      OUT_RELOC(ring, bo, 0, 0, 0);
      for (unsigned i = 0; i < sizeof(params) / 4; i++)
         OUT_RING(ring, words[i]);
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      for (unsigned i = 0; i < 2; i++) {
         OUT_PKT7(ring, CP_MEM_TO_MEM, 5);
         OUT_RING(ring, 0);
         OUT_RELOC(ring, bo, offsetof(struct ir3_driver_params_vs, vtxid_base) + i * 4, 0, 0);
         OUT_RELOC(ring, draw->indirect->memory->bo, src + offsets[i], 0, 0);
      }
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      OUT_WFI5(ring);
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
      /* count is dwords; A5xx native uploads use four-vec4 units. */
      OUT_PKT7(ring, CP_LOAD_STATE4, 3);
      OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) | CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                     CP_LOAD_STATE4_0_STATE_BLOCK(SB4_VS_SHADER) | CP_LOAD_STATE4_0_NUM_UNIT(count / 4));
      OUT_RELOC(ring, bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS), 0);
      fd_bo_del(bo);
   }
   OUT_WFI5(ring);
   for (unsigned i = 0; i < 2; i++) {
      OUT_PKT7(ring, CP_MEM_TO_REG, 3);
      OUT_RING(ring, CP_MEM_TO_REG_0_REG(REG_A5XX_VFD_INDEX_OFFSET + i) |
                     CP_MEM_TO_REG_0_CNT(1) | CP_MEM_TO_REG_0_WAIT_CACHE_FLUSH);
      OUT_RELOC(ring, draw->indirect->memory->bo, src + offsets[i], 0, 0);
   }
   return VK_SUCCESS;
}

static void
rd_gfx_draw_indirect(struct fd_ringbuffer *ring, const struct rd_draw *draw)
{
   uint32_t initiator = rd_gfx_draw_initiator(draw);
   if (draw->indexed) {
      unsigned size = draw->index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
      const struct rd_buffer *ib = draw->index_buffer;
      OUT_PKT7(ring, CP_DRAW_INDX_INDIRECT, 6);
      OUT_RING(ring, initiator | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                     CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(size == 2 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT));
      OUT_RELOC(ring, ib->memory->bo, ib->offset + draw->index_offset, 0, 0);
      OUT_RING(ring, MIN2((ib->vk.size - draw->index_offset) / size, UINT32_MAX));
   } else {
      OUT_PKT7(ring, CP_DRAW_INDIRECT, 3);
      OUT_RING(ring, initiator | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX));
   }
   OUT_RELOC(ring, draw->indirect->memory->bo,
      draw->indirect->offset + draw->indirect_offset, 0, 0);
}

static bool
rd_gfx_draw(struct fd_ringbuffer *ring, struct rd_device *device,
            const struct rd_render *render, const struct rd_draw *draw,
            struct rd_gfx_program_cache *program_cache, bool emit_viewport,
            uint32_t gmem_input_slot, bool binning)
{
   const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
   if (!rd_stage_resources_ready(gfx->vs.res,
                                 binning ? gfx->vs_binning.v : gfx->vs.v,
                                 draw->descriptors[0]) ||
       (!binning && !rd_stage_resources_ready(gfx->fs.res, gfx->fs.v, draw->descriptors[1]))) {
      /* Do not submit a draw with stale texture state. Valid resources pass
       * the same construction used by the emitter; no hardware guess here. */
      vk_device_set_lost(&device->vk, "Radish graphics resource preflight failed");
      return false;
   }
   const struct vk_dynamic_graphics_state *dyn = &gfx->dynamic;
   unsigned nr = 0;
   uint32_t components = 0;
   for (unsigned i = 0; i < render->color_count; i++) {
      if (render->color[i].view) {
         components |= 0xf << (4 * i);
         nr = i + 1;
      }
   }
   if (draw->rasterizer_discard)
      nr = 0;
   if (binning)
      nr = components = 0;
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_COMPONENTS, 1);
   OUT_RING(ring, components);
   /* depth and stencil (VkCompareOp and VkStencilOp map 1:1) */
   const struct vk_depth_stencil_state *ds = &draw->ds;
   bool has_depth = render->depth.view && vk_format_has_depth(render->depth.view->vk.format);
   const struct rd_image_view *sview = render->stencil.view;
   bool has_stencil = sview && vk_format_has_stencil(sview->vk.format);
   uint32_t depth_cntl = 0, stencil_cntl = 0, refmask = 0, refmask_bf = 0;
   if (has_depth && ds->depth.test_enable)
      depth_cntl |= A5XX_RB_DEPTH_CNTL_ZFUNC((enum adreno_compare_func)ds->depth.compare_op) |
                    A5XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A5XX_RB_DEPTH_CNTL_Z_READ_ENABLE |
                    COND(ds->depth.write_enable && !draw->rasterizer_discard, A5XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE);
   if (has_stencil && ds->stencil.test_enable) {
      const struct vk_stencil_test_face_state *f = &ds->stencil.front, *b = &ds->stencil.back;
      stencil_cntl = A5XX_RB_STENCIL_CONTROL_STENCIL_READ | A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE |
                     A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF |
                     A5XX_RB_STENCIL_CONTROL_FUNC((enum adreno_compare_func)f->op.compare) | A5XX_RB_STENCIL_CONTROL_FAIL((enum adreno_stencil_op)f->op.fail) |
                     A5XX_RB_STENCIL_CONTROL_ZPASS((enum adreno_stencil_op)f->op.pass) | A5XX_RB_STENCIL_CONTROL_ZFAIL((enum adreno_stencil_op)f->op.depth_fail) |
                     A5XX_RB_STENCIL_CONTROL_FUNC_BF((enum adreno_compare_func)b->op.compare) | A5XX_RB_STENCIL_CONTROL_FAIL_BF((enum adreno_stencil_op)b->op.fail) |
                     A5XX_RB_STENCIL_CONTROL_ZPASS_BF((enum adreno_stencil_op)b->op.pass) |
                     A5XX_RB_STENCIL_CONTROL_ZFAIL_BF((enum adreno_stencil_op)b->op.depth_fail);
      refmask = A5XX_RB_STENCILREFMASK_STENCILREF(f->reference) |
                A5XX_RB_STENCILREFMASK_STENCILMASK(f->compare_mask) |
                A5XX_RB_STENCILREFMASK_STENCILWRITEMASK(draw->rasterizer_discard ? 0 : f->write_mask);
      refmask_bf = A5XX_RB_STENCILREFMASK_BF_STENCILREF(b->reference) |
                   A5XX_RB_STENCILREFMASK_BF_STENCILMASK(b->compare_mask) |
                   A5XX_RB_STENCILREFMASK_BF_STENCILWRITEMASK(draw->rasterizer_discard ? 0 : b->write_mask);
   }
   bool fragz = !binning && (gfx->fs.v->no_earlyz || gfx->fs.v->has_kill || gfx->fs.v->writes_pos);
   OUT_PKT4(ring, REG_A5XX_RB_ALPHA_CONTROL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_STENCIL_CONTROL, 1);
   OUT_RING(ring, stencil_cntl);
   OUT_PKT4(ring, REG_A5XX_RB_STENCILREFMASK, 2);
   OUT_RING(ring, refmask);
   OUT_RING(ring, refmask_bf);
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_CNTL, 1);
   OUT_RING(ring, depth_cntl);
   OUT_PKT4(ring, REG_A5XX_GRAS_LRZ_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_PLANE_CNTL, 1);
   OUT_RING(ring, COND(fragz, A5XX_RB_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                  COND(fragz && gfx->fs.v->fragcoord_compmask, A5XX_RB_DEPTH_PLANE_CNTL_UNK1));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_DEPTH_PLANE_CNTL, 1);
   OUT_RING(ring, COND(!binning && fragz, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                  COND(fragz && gfx->fs.v->fragcoord_compmask, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_UNK1));

   /* Scissor: the dynamic or static scissor clipped to the render area. */
   int32_t minx = MAX2(draw->scissor.offset.x, render->area.offset.x);
   int32_t miny = MAX2(draw->scissor.offset.y, render->area.offset.y);
   int32_t maxx = MIN2((int64_t)draw->scissor.offset.x + draw->scissor.extent.width,
                       (int64_t)render->area.offset.x + render->area.extent.width) - 1;
   int32_t maxy = MIN2((int64_t)draw->scissor.offset.y + draw->scissor.extent.height,
                       (int64_t)render->area.offset.y + render->area.extent.height) - 1;
   if (maxx < minx || maxy < miny) {
      /* Empty scissor: nothing to draw. */
      return false;
   }
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0, 2);
   OUT_RING(ring, A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(miny));
   OUT_RING(ring, A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(maxx) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(maxy));
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0, 2);
   OUT_RING(ring, A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(miny));
   OUT_RING(ring, A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(maxx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(maxy));

   if (emit_viewport)
      rd_gfx_viewport(ring, &draw->viewport);

   unsigned max_loc;
   /* Program switches change constant-bank layout. Reuse only immutable
    * shader data within this render's consecutive same-program draws. */
   bool load_static = !debug_get_option_gfx_const_reuse() || !program_cache ||
                      program_cache->pipeline != gfx;
   if (program_cache && program_cache->pipeline == gfx) {
      max_loc = program_cache->max_loc;
   } else {
      max_loc = rd_gfx_program(ring, gfx, binning);
      if (program_cache) {
         program_cache->pipeline = gfx;
         program_cache->max_loc = max_loc;
      }
   }

   uint32_t su_cntl = A5XX_GRAS_SU_CNTL_LINEHALFWIDTH(draw->line_width / 2.0f) |
                      COND(draw->bias_enable, A5XX_GRAS_SU_CNTL_POLY_OFFSET) |
                      A5XX_GRAS_SU_CNTL_LINE_MODE(render->samples > 1 ? RECTANGULAR : BRESENHAM);
   if (draw->cull & VK_CULL_MODE_FRONT_BIT)
      su_cntl |= A5XX_GRAS_SU_CNTL_CULL_FRONT;
   if (draw->cull & VK_CULL_MODE_BACK_BIT)
      su_cntl |= A5XX_GRAS_SU_CNTL_CULL_BACK;
   if (draw->front == VK_FRONT_FACE_CLOCKWISE)
      su_cntl |= A5XX_GRAS_SU_CNTL_FRONT_CW;
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_CNTL, 1);
   OUT_RING(ring, su_cntl);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POINT_MINMAX, 2);
   OUT_RING(ring, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
   OUT_RING(ring, A5XX_GRAS_SU_POINT_SIZE(1.0f));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POLY_OFFSET_SCALE, 3);
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_SCALE(draw->bias_enable ? draw->bias_slope : 0));
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_OFFSET(draw->bias_enable ? draw->bias_constant : 0));
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_OFFSET_CLAMP(draw->bias_enable ? draw->bias_clamp : 0));
   OUT_PKT4(ring, REG_A5XX_PC_RASTER_CNTL, 1);
   OUT_RING(ring, rd_polygon_raster_cntl(draw->polygon_mode));
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_CNTL, 1);
   OUT_RING(ring, A5XX_GRAS_CL_CNTL_ZERO_GB_SCALE_Z);
   /* Vulkan's provoking vertex is the first one (PC_PRIMITIVE_CNTL below). */

   uint32_t posz_regid = binning ? regid(63, 0) : ir3_find_output_regid(gfx->fs.v, FRAG_RESULT_DEPTH);
   uint32_t smask_regid = binning ? regid(63, 0) : ir3_find_output_regid(gfx->fs.v, FRAG_RESULT_SAMPLE_MASK);
   OUT_PKT4(ring, REG_A5XX_RB_FS_OUTPUT_CNTL, 1);
   OUT_RING(ring, A5XX_RB_FS_OUTPUT_CNTL_MRT(nr) |
                  COND(!binning && gfx->fs.v->writes_pos, A5XX_RB_FS_OUTPUT_CNTL_FRAG_WRITES_Z) |
                  COND(VALIDREG(smask_regid), A5XX_RB_FS_OUTPUT_CNTL_FRAG_WRITES_SAMPMASK));
   OUT_PKT4(ring, REG_A5XX_SP_FS_OUTPUT_CNTL, 1);
   OUT_RING(ring, A5XX_SP_FS_OUTPUT_CNTL_MRT(nr) |
                  A5XX_SP_FS_OUTPUT_CNTL_DEPTH_REGID(binning ? regid(63, 0) : posz_regid) |
                  A5XX_SP_FS_OUTPUT_CNTL_SAMPLEMASK_REGID(binning ? regid(63, 0) : smask_regid));

   int32_t vertex_base = draw->indexed ? draw->vertex_offset : (int32_t)draw->first_vertex;
   rd_gfx_consts(ring, device, &gfx->vs, SB4_VS_SHADER,
                  draw, draw->descriptors[0], vertex_base, render->view_index, true, load_static);
   if (!binning)
      rd_gfx_consts(ring, device, &gfx->fs, SB4_FS_SHADER, draw, draw->descriptors[1], 0,
                    render->view_index, gmem_input_slot == UINT32_MAX, load_static);

   /* blending */
   uint32_t mrt_blend = 0;
   if (!binning) {
   for (unsigned i = 0; i < A5XX_MAX_RENDER_TARGETS; i++) {
      const struct vk_color_blend_attachment_state *a =
         i < draw->cb.attachment_count ? &draw->cb.attachments[i] : NULL;
      uint32_t mask = (a && !draw->rasterizer_discard) ? a->write_mask : 0;
      uint32_t control = A5XX_RB_MRT_CONTROL_ROP_CODE(ROP_COPY) |
                         A5XX_RB_MRT_CONTROL_COMPONENT_ENABLE(mask);
      uint32_t blend = 0;
      bool is_int = false, has_alpha = true;
      if (i < render->color_count && render->color[i].view) {
         enum pipe_format pf = vk_format_to_pipe_format(render->color[i].view->vk.format);
         is_int = util_format_is_pure_integer(pf);
         has_alpha = util_format_has_alpha(pf);
      }
      if (a && a->blend_enable && !is_int) {
         blend = A5XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(rd_blend_factor(a->src_color_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(rd_blend_op(a->color_blend_op)) |
                 A5XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(rd_blend_factor(a->dst_color_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(rd_blend_factor(a->src_alpha_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(rd_blend_op(a->alpha_blend_op)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(rd_blend_factor(a->dst_alpha_blend_factor));
         control |= A5XX_RB_MRT_CONTROL_BLEND | COND(has_alpha, A5XX_RB_MRT_CONTROL_BLEND2);
         mrt_blend |= 1u << i;
      }
      OUT_PKT4(ring, REG_A5XX_RB_MRT_CONTROL(i), 1);
      OUT_RING(ring, control);
      OUT_PKT4(ring, REG_A5XX_RB_MRT_BLEND_CONTROL(i), 1);
      OUT_RING(ring, blend);
   }
   OUT_PKT4(ring, REG_A5XX_SP_BLEND_CNTL, 1);
   OUT_RING(ring, A5XX_SP_BLEND_CNTL_ENABLE_BLEND(mrt_blend) | A5XX_SP_BLEND_CNTL_UNK8 |
                  COND(draw->alpha_to_coverage, A5XX_SP_BLEND_CNTL_ALPHA_TO_COVERAGE));
   OUT_PKT4(ring, REG_A5XX_RB_BLEND_CNTL, 1);
   OUT_RING(ring, A5XX_RB_BLEND_CNTL_ENABLE_BLEND(mrt_blend) | A5XX_RB_BLEND_CNTL_INDEPENDENT_BLEND |
                  COND(draw->alpha_to_coverage, A5XX_RB_BLEND_CNTL_ALPHA_TO_COVERAGE) |
                  A5XX_RB_BLEND_CNTL_SAMPLE_MASK(draw->sample_mask));
   const float *bc = draw->cb.blend_constants;
   OUT_PKT4(ring, REG_A5XX_RB_BLEND_RED, 8);
   for (unsigned c = 0; c < 4; c++) {
      OUT_RING(ring, A5XX_RB_BLEND_RED_FLOAT(bc[c]) |
                     A5XX_RB_BLEND_RED_UINT(CLAMP(bc[c], 0.f, 1.f) * 0xff) |
                     A5XX_RB_BLEND_RED_SINT(CLAMP(bc[c], -1.f, 1.f) * 0x7f));
      OUT_RING(ring, A5XX_RB_BLEND_RED_F32(bc[c]));
   }
   }

   const struct rd_pipeline *vres = gfx->vs.res, *fres = gfx->fs.res;
   bool resources_unchanged = !binning && rd_gfx_resources_unchanged(program_cache, gfx, draw,
                                                                      gmem_input_slot);
   if (!resources_unchanged) {
      if (program_cache && !binning)
         program_cache->resources_changed = true;
      rd_emit_stage_textures(device, ring, SB4_VS_TEX, vres,
                             binning ? gfx->vs_binning.v : gfx->vs.v,
                             draw->descriptors[0], UINT32_MAX);
      rd_emit_stage_image_constants(ring, vres,
                                    binning ? gfx->vs_binning.v : gfx->vs.v,
                                    draw->descriptors[0], SB4_VS_SHADER);
      if (!binning)
         rd_emit_stage_textures(device, ring, SB4_FS_TEX, fres, gfx->fs.v,
                                draw->descriptors[1], gmem_input_slot);
      if (!binning && (fres->buffer_count || fres->resource_usage.image_count))
         rd_emit_stage_ibos(device, ring, fres, gfx->fs.v, draw->descriptors[1]);
   }
   if (program_cache && gmem_input_slot == UINT32_MAX) {
      program_cache->resource_pipeline = gfx;
      program_cache->vs_descriptors = draw->descriptors[0];
      program_cache->fs_descriptors = draw->descriptors[1];
   } else if (program_cache) {
      program_cache->resource_pipeline = NULL;
      program_cache->vs_descriptors = NULL;
      program_cache->fs_descriptors = NULL;
   }
   OUT_PKT4(ring, REG_A5XX_TPL1_VS_TEX_COUNT, 1);
   OUT_RING(ring, MAX2(MAX2(vres->resource_usage.texture_count, vres->resource_usage.sampler_count),
                      (binning ? gfx->vs_binning.v : gfx->vs.v)->image_mapping.tex_base +
                      (binning ? gfx->vs_binning.v : gfx->vs.v)->image_mapping.num_tex));
   OUT_PKT4(ring, REG_A5XX_TPL1_FS_TEX_COUNT, 1);
   /* a5xx.xml defines TEX_COUNT as a whole reg32 uint, not a 4-bit field:
    * the 20 slots including input attachments are representable here. */
   OUT_RING(ring, binning ? 0 : MAX2(fres->resource_usage.texture_count, fres->resource_usage.sampler_count));
   OUT_PKT4(ring, REG_A5XX_TPL1_CS_TEX_COUNT, 1);
   OUT_RING(ring, 0);

   rd_gfx_vertex_buffers(ring, device, gfx, draw,
                         binning ? gfx->vs_binning.v : gfx->vs.v);
   OUT_PKT4(ring, REG_A5XX_VFD_INDEX_OFFSET, 2);
   OUT_RING(ring, vertex_base);
   OUT_RING(ring, draw->first_instance);
   if (draw->indexed && draw->index_type != VK_INDEX_TYPE_UINT16 &&
       draw->index_type != VK_INDEX_TYPE_UINT32)
      return false;
   uint32_t index_size = draw->index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
   bool restart = dyn->ia.primitive_restart_enable && draw->indexed;
   OUT_PKT4(ring, REG_A5XX_PC_RESTART_INDEX, 1);
   OUT_RING(ring, restart ? (index_size == 2 ? 0xffff : 0xffffffff) : 0xffffffff);
   OUT_PKT4(ring, REG_A5XX_PC_PRIMITIVE_CNTL, 1);
   OUT_RING(ring, A5XX_PC_PRIMITIVE_CNTL_STRIDE_IN_VPC(max_loc) |
                  COND(restart, A5XX_PC_PRIMITIVE_CNTL_PRIMITIVE_RESTART));
   /* No SAMPLES_PASSED bits: the sample counter counts without them in
    * bypass mode, and with them set a draw stopped rasterizing after its
    * first 12 vertices (probe: tests/gfx/triangle vbo, TRI_QUADS+TRI_STATS). */
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_CNTL, 1);
   OUT_RING(ring, 0x8 | COND(binning, A5XX_RB_RENDER_CNTL_BINNING_PASS |
                                     A5XX_RB_RENDER_CNTL_DISABLE_COLOR_PIPE));
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_CNTL, 1);
   OUT_RING(ring, 0x8 | COND(binning, A5XX_GRAS_SC_CNTL_BINNING_PASS));

   /* In the tiled consumer IB, emit setup only. The caller programs the
    * input attachment and coordinates after switching shaders, then draws. */
   if (gmem_input_slot != UINT32_MAX) {
      assert(!draw->indexed);
      return true;
   }
   if (draw->indirect) {
      if (rd_gfx_indirect_params(device, ring, draw) != VK_SUCCESS) {
         vk_device_set_lost(&device->vk, "Radish indirect parameter allocation failed");
         return false;
      }
      rd_gfx_draw_indirect(ring, draw);
      return true;
   }
   if (draw->indexed) {
      const struct rd_buffer *ib = draw->index_buffer;
      VkDeviceSize first_offset = (VkDeviceSize)draw->first_index * index_size;
      if (!ib || !ib->memory || first_offset > ib->vk.size - MIN2(draw->index_offset, ib->vk.size) ||
          draw->index_offset > ib->vk.size)
         return false;
      VkDeviceSize offset = draw->index_offset + first_offset;
      VkDeviceSize available = ib->vk.size - offset;
      uint32_t max_indices = available / index_size;
      if (draw->vertex_count > max_indices)
         return false;
      OUT_PKT7(ring, CP_DRAW_INDX_OFFSET, 7);
       OUT_RING(ring, rd_gfx_draw_initiator(draw) |
                      (program_cache && program_cache->use_visibility ?
                         CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) : 0) |
                      CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                     CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(index_size == 2 ? INDEX4_SIZE_16_BIT :
                                                                        INDEX4_SIZE_32_BIT));
      OUT_RING(ring, draw->instance_count);
      OUT_RING(ring, draw->vertex_count);
      OUT_RING(ring, 0);
      OUT_RELOC(ring, ib->memory->bo, ib->offset + offset, 0, 0);
      OUT_RING(ring, max_indices);
   } else {
      rd_gfx_draw_auto(ring, draw, program_cache && program_cache->use_visibility);
   }
   return true;
}

/* Indirect parameters are read on the CPU: commands run in order and each
 * submission completes before the next, so earlier writes are visible. */
static VkResult
rd_resolve_draw_indirect(struct rd_device *device, struct rd_draw *draw)
{
   const struct rd_buffer *buffer = draw->indirect;
   VkDeviceSize size = draw->indexed ? sizeof(VkDrawIndexedIndirectCommand) :
                                       sizeof(VkDrawIndirectCommand);
   if (!buffer || !buffer->memory || draw->indirect_offset > buffer->vk.size ||
       size > buffer->vk.size - draw->indirect_offset)
      return VK_ERROR_UNKNOWN;
   if (fd_bo_cpu_prep(buffer->memory->bo, device->pipe, FD_BO_PREP_READ))
      return VK_ERROR_DEVICE_LOST;
   const uint8_t *map = fd_bo_map(buffer->memory->bo);
   if (!map)
      return VK_ERROR_MEMORY_MAP_FAILED;
   map += buffer->offset + draw->indirect_offset;
   if (buffer->memory->cached)
      util_flush_inval_range((void *)map, size);
   __sync_synchronize();
   if (draw->indexed) {
      VkDrawIndexedIndirectCommand c;
      memcpy(&c, map, sizeof(c));
      draw->vertex_count = c.indexCount;
      draw->instance_count = c.instanceCount;
      draw->first_index = c.firstIndex;
      draw->vertex_offset = c.vertexOffset;
      draw->first_instance = c.firstInstance;
   } else {
      VkDrawIndirectCommand c;
      memcpy(&c, map, sizeof(c));
      draw->vertex_count = c.vertexCount;
      draw->instance_count = c.instanceCount;
      draw->first_vertex = c.firstVertex;
      draw->first_instance = c.firstInstance;
   }
   draw->indirect = NULL;
   return VK_SUCCESS;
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

static bool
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

static VkResult rd_render_resolves(struct rd_device *device, const struct rd_render *render);
static VkResult rd_execute_render_tiled_ds(struct rd_device *device, const struct rd_render *render,
                                         struct rd_submit_window *window);
static bool rd_gmem_draw_needs_idle(const struct rd_draw *previous, const struct rd_draw *draw);

static void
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

static void
rd_render_timestamp_emit(struct fd_ringbuffer *ring, struct fd_bo *bo, unsigned offset)
{
   OUT_PKT7(ring, CP_EVENT_WRITE, 4);
   OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(RB_DONE_TS) | CP_EVENT_WRITE_0_TIMESTAMP);
   OUT_RELOC(ring, bo, offset, 0, 0);
   OUT_RING(ring, 0);
}

static struct fd_bo *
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

static uint32_t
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

static void
rd_render_detail_end(struct fd_ringbuffer *ring, struct fd_bo *bo, uint32_t index)
{
   if (index != UINT32_MAX)
      rd_render_timestamp_emit(ring, bo, 32 + sizeof(struct rd_render_detail_header) +
         index * sizeof(struct rd_render_detail_slot) + sizeof(uint64_t));
}

struct rd_render_batch {
   struct fd_submit *submit;
   struct fd_ringbuffer *ring;
};

static VkResult
rd_execute_render_direct(struct rd_device *device, const struct rd_render *render,
                         struct rd_submit_window *window, const struct rd_render_batch *batch);

bool rd_execute_render_gmem_supported(struct rd_device *device,
                                      const struct rd_render *render);
static VkResult rd_execute_render_gmem(struct rd_device *device,
                                       const struct rd_render *render,
                                       struct rd_submit_window *window);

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

static VkResult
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

static VkResult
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

static bool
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

VKAPI_ATTR void VKAPI_CALL
rd_CmdClearAttachments(VkCommandBuffer handle, uint32_t count, const VkClearAttachment *attachments,
                       uint32_t rect_count, const VkClearRect *rects)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   struct rd_render *render = command->render;
   if (!render && command->render_continue) {
      render = command->render = rd_render_new(command);
      if (!render)
         return;
      render->continued = true;
   }
   if (!render || (count && !attachments) || (rect_count && !rects)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   uint32_t colors = render->continued ? command->inherit_color_count : render->color_count;
   for (uint32_t i = 0; i < count; i++) {
      if ((attachments[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) &&
          attachments[i].colorAttachment >= MIN2(colors, RD_MAX_RTS)) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
   }
   for (uint32_t r = 0; r < rect_count; r++) {
      uint32_t first = rects[r].baseArrayLayer, layers = rects[r].layerCount;
      if (!layers || (!render->continued && !rd_clear_rect_fits(render, rects[r].rect, first, layers)) ||
          (render->continued && command->inherit_view_mask && (first || layers != 1))) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      for (uint32_t i = 0; i < count; i++) {
         const VkClearAttachment *a = &attachments[i];
         if (a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            if (!rd_render_add_clear(command, render, rects[r].rect, a->colorAttachment, 0,
                                     a->clearValue, first, layers))
               return;
         } else {
            if (!rd_render_add_clear(command, render, rects[r].rect, -1, a->aspectMask,
                                     a->clearValue, first, layers))
               return;
         }
      }
   }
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
static struct rd_pipeline *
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

static VkResult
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
static void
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

static unsigned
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

/* --- recording ---------------------------------------------------------------- */

static bool
rd_meta_subresource(const struct vk_image *image, const VkImageSubresourceLayers *sub,
                    uint32_t *layers, VkExtent3D *extent)
{
   if (image->aspects != VK_IMAGE_ASPECT_COLOR_BIT || sub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       sub->mipLevel >= image->mip_levels || sub->baseArrayLayer >= image->array_layers)
      return false;
   *layers = vk_image_subresource_layer_count(image, sub);
   if (!*layers || *layers > image->array_layers - sub->baseArrayLayer)
      return false;
   *extent = vk_image_mip_level_extent(image, sub->mipLevel);
   return true;
}

static bool
rd_offset_fits(VkExtent3D limit, VkOffset3D offset)
{
   return (uint32_t)offset.x <= limit.width && (uint32_t)offset.y <= limit.height &&
          (uint32_t)offset.z <= limit.depth;
}

static bool
rd_resolve_box_fits(VkExtent3D limit, VkOffset3D offset, VkExtent3D size)
{
   return rd_offset_fits(limit, offset) && size.width && size.height && size.depth &&
          size.width <= limit.width - offset.x && size.height <= limit.height - offset.y &&
          size.depth <= limit.depth - offset.z;
}

static bool
rd_meta_images_valid(const struct rd_command_buffer *cmd, const struct rd_image *src,
                     VkImageLayout src_layout, const struct rd_image *dst, VkImageLayout dst_layout)
{
   return !cmd->render && !cmd->render_continue && src && dst &&
          (src->vk.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
          (dst->vk.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
          (src_layout == VK_IMAGE_LAYOUT_GENERAL || src_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
          (dst_layout == VK_IMAGE_LAYOUT_GENERAL || dst_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
}

static VkFormatFeatureFlags
rd_meta_format_features(struct rd_command_buffer *cmd, const struct rd_image *image)
{
   VkFormatProperties2 props = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2 };
   rd_GetPhysicalDeviceFormatProperties2(vk_physical_device_to_handle(cmd->vk.base.device->physical),
                                         image->vk.format, &props);
   /* Radish reports optimal-tiling features for its supported DRM modifier. */
   return image->vk.tiling == VK_IMAGE_TILING_LINEAR ? props.formatProperties.linearTilingFeatures :
                                                       props.formatProperties.optimalTilingFeatures;
}

static void
rd_offsets(int32_t out[2][3], const VkOffset3D in[2])
{
   for (unsigned i = 0; i < 2; i++) {
      out[i][0] = in[i].x;
      out[i][1] = in[i].y;
      out[i][2] = in[i].z;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBlitImage2(VkCommandBuffer handle, const VkBlitImageInfo2 *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   VK_FROM_HANDLE(rd_image, src, info->srcImage);
   VK_FROM_HANDLE(rd_image, dst, info->dstImage);
   VkFormatFeatureFlags src_features = VK_FORMAT_FEATURE_BLIT_SRC_BIT;
   if (info->filter == VK_FILTER_LINEAR)
      src_features |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   if (!rd_meta_images_valid(command, src, info->srcImageLayout, dst, info->dstImageLayout) ||
       (info->regionCount && !info->pRegions) || src->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT || rd_format_type(src->vk.format) != rd_format_type(dst->vk.format) ||
       (info->filter != VK_FILTER_NEAREST && info->filter != VK_FILTER_LINEAR) ||
       (rd_meta_format_features(command, src) & src_features) != src_features ||
       !(rd_meta_format_features(command, dst) & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageBlit2 *r = &info->pRegions[i];
      uint32_t src_layers, dst_layers;
      VkExtent3D se, de;
      if (!rd_meta_subresource(&src->vk, &r->srcSubresource, &src_layers, &se) ||
          !rd_meta_subresource(&dst->vk, &r->dstSubresource, &dst_layers, &de) ||
          src_layers != dst_layers || !rd_offset_fits(se, r->srcOffsets[0]) ||
          !rd_offset_fits(se, r->srcOffsets[1]) || !rd_offset_fits(de, r->dstOffsets[0]) ||
          !rd_offset_fits(de, r->dstOffsets[1])) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_SCALED;
      blit->src = src;
      blit->dst = dst;
      blit->src_level = r->srcSubresource.mipLevel;
      blit->dst_level = r->dstSubresource.mipLevel;
      blit->src_layer = r->srcSubresource.baseArrayLayer;
      blit->dst_layer = r->dstSubresource.baseArrayLayer;
      blit->layers = src_layers;
      blit->filter = info->filter;
      blit->aspects = r->srcSubresource.aspectMask;
      rd_offsets(blit->src_offsets, r->srcOffsets);
      rd_offsets(blit->dst_offsets, r->dstOffsets);
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdResolveImage2(VkCommandBuffer handle, const VkResolveImageInfo2 *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   VK_FROM_HANDLE(rd_image, src, info->srcImage);
   VK_FROM_HANDLE(rd_image, dst, info->dstImage);
   if (!rd_meta_images_valid(command, src, info->srcImageLayout, dst, info->dstImageLayout) ||
       (info->regionCount && !info->pRegions) || src->vk.samples != VK_SAMPLE_COUNT_4_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT || src->vk.format != dst->vk.format ||
       !(rd_meta_format_features(command, dst) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageResolve2 *r = &info->pRegions[i];
      uint32_t src_layers, dst_layers;
      VkExtent3D se, de;
      if (!rd_meta_subresource(&src->vk, &r->srcSubresource, &src_layers, &se) ||
          !rd_meta_subresource(&dst->vk, &r->dstSubresource, &dst_layers, &de) ||
          src_layers != dst_layers || !rd_resolve_box_fits(se, r->srcOffset, r->extent) ||
          !rd_resolve_box_fits(de, r->dstOffset, r->extent)) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_RESOLVE;
      blit->src = src;
      blit->dst = dst;
      blit->src_level = r->srcSubresource.mipLevel;
      blit->dst_level = r->dstSubresource.mipLevel;
      blit->src_layer = r->srcSubresource.baseArrayLayer;
      blit->dst_layer = r->dstSubresource.baseArrayLayer;
      blit->layers = src_layers;
      blit->aspects = r->srcSubresource.aspectMask;
      VkOffset3D src_offsets[2] = { r->srcOffset, { r->srcOffset.x + r->extent.width,
         r->srcOffset.y + r->extent.height, r->srcOffset.z + r->extent.depth } };
      VkOffset3D dst_offsets[2] = { r->dstOffset, { r->dstOffset.x + r->extent.width,
         r->dstOffset.y + r->extent.height, r->dstOffset.z + r->extent.depth } };
      rd_offsets(blit->src_offsets, src_offsets);
      rd_offsets(blit->dst_offsets, dst_offsets);
   }
}

static bool
rd_clear_ds_range_valid(const struct vk_image *image, const VkImageSubresourceRange *range)
{
   const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   if (!range->aspectMask || (range->aspectMask & ~ds) ||
       (range->aspectMask & ~image->aspects) ||
       !(vk_image_usage(image, range->aspectMask) & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
       range->baseMipLevel >= image->mip_levels || range->baseArrayLayer >= image->array_layers)
      return false;

   uint32_t levels = vk_image_subresource_level_count(image, range);
   uint32_t layers = vk_image_subresource_layer_count(image, range);
   return levels && levels <= image->mip_levels - range->baseMipLevel &&
          layers && layers <= image->array_layers - range->baseArrayLayer;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdClearDepthStencilImage(VkCommandBuffer handle, VkImage image_handle, VkImageLayout layout,
                             const VkClearDepthStencilValue *value, uint32_t count,
                             const VkImageSubresourceRange *ranges)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_image, image, image_handle);
   if (command->render || command->render_continue || !image || !value || (count && !ranges) ||
       (layout != VK_IMAGE_LAYOUT_GENERAL && layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      if (!rd_clear_ds_range_valid(&image->vk, &ranges[i])) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_CLEAR_DS;
      blit->dst = image;
      blit->dst_level = ranges[i].baseMipLevel;
      blit->levels = vk_image_subresource_level_count(&image->vk, &ranges[i]);
      blit->dst_layer = ranges[i].baseArrayLayer;
      blit->layers = vk_image_subresource_layer_count(&image->vk, &ranges[i]);
      blit->aspects = ranges[i].aspectMask;
      blit->clear = *value;
   }
}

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

static VkResult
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
