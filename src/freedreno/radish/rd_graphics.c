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
#include "rd_graphics_internal.h"

#undef DEBUG_GET_ONCE_BOOL_OPTION
#undef DEBUG_GET_ONCE_NUM_OPTION
/* These option getters are shared by the split graphics files. */
#define DEBUG_GET_ONCE_BOOL_OPTION(sufix, name, dfault) \
bool \
debug_get_option_ ## sufix (void) \
{ \
   static bool initialized = false; \
   static bool value; \
   if (unlikely(!p_atomic_read_relaxed(&initialized))) { \
      const char *str = debug_get_option_cached(name, NULL); \
      bool parsed_value = debug_parse_bool_option(str, dfault); \
      p_atomic_set(&value, parsed_value); \
      p_atomic_set(&initialized, true); \
   } \
   return value; \
}
#define DEBUG_GET_ONCE_NUM_OPTION(sufix, name, dfault) \
int64_t \
debug_get_option_ ## sufix (void) \
{ \
   static bool initialized = false; \
   static int64_t value; \
   if (unlikely(!p_atomic_read_relaxed(&initialized))) { \
      const char *str = debug_get_option_cached(name, NULL); \
      int64_t parsed_value = debug_parse_num_option(str, dfault); \
      p_atomic_set(&value, parsed_value); \
      p_atomic_set(&initialized, true); \
   } \
   return value; \
}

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

