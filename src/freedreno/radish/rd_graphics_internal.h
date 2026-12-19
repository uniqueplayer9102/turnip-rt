/*
 * Private declarations shared by the split Radish graphics source files.
 * Pure helpers shared with host tests stay in rd_graphics_helpers.h.
 */
#ifndef RD_GRAPHICS_INTERNAL_H
#define RD_GRAPHICS_INTERNAL_H

#include "rd_private.h"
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

/* Push-constant layout shared by shader lowering and program emission. */
#define RD_GFX_PUSH_DWORDS RD_MAX_PUSH_CONSTANTS_DWORDS
/* One vec4 after the buffer addresses: x = view index, yz = input tile origin. */
#define RD_GFX_VIEW_DWORD (RD_GFX_PUSH_DWORDS + 2 * RD_GFX_MAX_BUFFERS)
#define RD_GFX_BUFFER_SIZE_DWORD (RD_GFX_VIEW_DWORD + 4)
#define RD_GFX_CONST_VEC4 ((RD_GFX_BUFFER_SIZE_DWORD + RD_GFX_MAX_BUFFERS) / 4)

struct rd_gfx_program_cache {
   const struct rd_gfx_pipeline *pipeline;
   unsigned max_loc;
   const struct rd_gfx_pipeline *resource_pipeline;
   const struct rd_descriptor *vs_descriptors, *fs_descriptors;
   bool resources_changed;
   bool use_visibility;
};

struct rd_render_batch {
   struct fd_submit *submit;
   struct fd_ringbuffer *ring;
};

enum ir3_wavesize_option rd_fragment_wavesize(void);
bool rd_graphics_enabled(void);
bool rd_gmem_fp16_subpass_enabled(void);

bool debug_get_option_gmem(void);
bool debug_get_option_gmem_hw_binning(void);
bool debug_get_option_gmem_hw_binning_consume(void);
bool debug_get_option_gmem_hw_binning_debug(void);
bool debug_get_option_gmem_cull(void);
bool debug_get_option_gmem_viewport_reuse(void);
bool debug_get_option_gmem_dump(void);
bool debug_get_option_gmem_elide_clear_load(void);
bool debug_get_option_gmem_damage_tiles(void);
bool debug_get_option_async_depth_stencil(void);
bool debug_get_option_readonly_bo_tracking(void);
bool debug_get_option_gfx_const_reuse(void);
bool debug_get_option_native_draw_indirect(void);
bool debug_get_option_draw_indirect_debug(void);
bool debug_get_option_render_gpu_timing(void);
bool debug_get_option_render_gpu_detail(void);
bool debug_get_option_query_free_render(void);
bool debug_get_option_no_coverage_pass(void);
bool debug_get_option_render_query_debug(void);
bool debug_get_option_debug_queries(void);
bool debug_get_option_gmem_conversion_pass(void);
bool debug_get_option_gmem_fp16_subpass(void);
bool debug_get_option_local_read_prototype(void);
int64_t debug_get_option_gmem_stop(void);
int64_t debug_get_option_gmem_min_draws(void);
int64_t debug_get_option_gmem_fp16_bin_w(void);
int64_t debug_get_option_gmem_fp16_bin_h(void);
bool debug_get_option_descriptor_arena(void);
bool debug_get_option_draw_descriptor_cache(void);
bool debug_get_option_gfx_push_ranges(void);

bool rd_area_fits(VkRect2D area, uint32_t width, uint32_t height);
bool rd_clear_ds_range_valid(const struct vk_image *image, const VkImageSubresourceRange *range);
bool rd_clear_rect_fits(const struct rd_render *render, VkRect2D rect, uint32_t first, uint32_t count);
VkResult rd_create_graphics_pipeline(struct rd_device *device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *allocator, VkPipeline *out);
bool rd_draw_uses_input_attachment(const struct rd_draw *draw);
void rd_event(struct fd_ringbuffer *ring, struct rd_device *device, enum vgt_event_type evt, bool timestamp);
VkResult rd_execute_render(struct rd_device *device, const struct rd_render *render, struct rd_submit_window *window);
VkResult rd_execute_render_direct(struct rd_device *device, const struct rd_render *render, struct rd_submit_window *window, const struct rd_render_batch *batch);
VkResult rd_execute_render_gmem(struct rd_device *device, const struct rd_render *render, struct rd_submit_window *window);
bool rd_execute_render_gmem_supported(struct rd_device *device, const struct rd_render *render);
VkResult rd_execute_render_tiled_ds(struct rd_device *device, const struct rd_render *render, struct rd_submit_window *window);
unsigned rd_format_type(VkFormat format);
void rd_gfx_const(struct fd_ringbuffer *ring, enum a4xx_state_block sb, uint32_t constid, uint32_t sizedwords, const uint32_t *dwords);
void rd_gfx_depth_buffer(struct fd_ringbuffer *ring, const struct rd_render *render);
bool rd_gfx_draw(struct fd_ringbuffer *ring, struct rd_device *device, const struct rd_render *render, const struct rd_draw *draw, struct rd_gfx_program_cache *program_cache, bool emit_viewport, uint32_t gmem_input_slot, bool binning);
void rd_gfx_draw_auto(struct fd_ringbuffer *ring, const struct rd_draw *draw, bool use_visibility);
void rd_gfx_restore(struct fd_ringbuffer *ring, struct rd_device *device);
void rd_gfx_viewport(struct fd_ringbuffer *ring, const VkViewport *vp);
void rd_gmem_tag_subpass(struct rd_render *render, const struct vk_command_buffer *cmd);
void rd_internal_view(struct rd_image_view *view, struct rd_image *image, VkImageViewType type, VkImageAspectFlags aspects, uint32_t level, uint32_t layer);
bool rd_local_read_draw_count_valid(unsigned producer, unsigned consumer, bool prototype);
bool rd_local_read_format_pair_valid(VkFormat producer, VkFormat consumer, bool prototype);
bool rd_local_read_pattern_valid(VkImageLayout producer, VkImageLayout input, VkImageLayout consumer, uint32_t input_index, uint32_t output_location);
VkFormatFeatureFlags rd_meta_format_features(struct rd_command_buffer *cmd, const struct rd_image *image);
bool rd_meta_images_valid(const struct rd_command_buffer *cmd, const struct rd_image *src, VkImageLayout src_layout, const struct rd_image *dst, VkImageLayout dst_layout);
struct rd_pipeline * rd_meta_pipeline(struct rd_device *device, struct rd_pipeline **slot, nir_shader *(*make_fs)(struct rd_device *, unsigned), unsigned variant, VkDescriptorType type);
bool rd_meta_subresource(const struct vk_image *image, const VkImageSubresourceLayers *sub, uint32_t *layers, VkExtent3D *extent);
bool rd_multi_draw_args_valid(uint32_t count, uint32_t stride, size_t element_size);
bool rd_native_draw_supported(const struct rd_draw *draw);
bool rd_offset_fits(VkExtent3D limit, VkOffset3D offset);
void rd_offsets(int32_t out[2][3], const VkOffset3D in[2]);
struct rd_draw * rd_record_draw(struct rd_command_buffer *command, bool ordinary);
void rd_record_indirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset, uint32_t count, uint32_t stride, bool indexed, VkBuffer count_buffer, VkDeviceSize count_offset);
struct rd_draw * rd_record_multi_draw(struct rd_command_buffer *command, struct rd_draw *state, bool *initialized);
bool rd_render_add_clear(struct rd_command_buffer *command, struct rd_render *render, VkRect2D rect, int color, VkImageAspectFlags aspects, VkClearValue value, uint32_t layer_first, uint32_t layer_count);
struct rd_draw * rd_render_append_draw(struct rd_command_buffer *command, struct rd_render *render, const struct rd_draw *draw);
bool rd_render_append_meta_draw(struct util_dynarray *draws, const struct rd_draw *draw);
bool rd_render_append_query(struct util_dynarray *queries, const struct rd_render_query *query);
bool rd_render_attachment(struct rd_render_attachment *out, const VkRenderingAttachmentInfo *info, VkRect2D area, uint32_t layers);
uint32_t rd_render_detail_begin(struct fd_ringbuffer *ring, struct fd_bo *bo, enum rd_render_detail_phase phase, uint32_t draw);
void rd_render_detail_end(struct fd_ringbuffer *ring, struct fd_bo *bo, uint32_t index);
void rd_render_free(struct rd_command_buffer *command, struct rd_render *render);
bool rd_render_needs_query_accounting(struct rd_device *device, const struct rd_render *render);
struct rd_render * rd_render_new(struct rd_command_buffer *command);
bool rd_render_pass_none(struct rd_render *render, const struct vk_render_pass *pass, uint32_t subpass_idx);
bool rd_render_query(struct rd_command_buffer *command, struct rd_query_pool *pool, uint32_t query, bool end);
VkResult rd_render_resolves(struct rd_device *device, const struct rd_render *render);
struct fd_bo * rd_render_timer_prepare(struct rd_device *device, struct fd_ringbuffer *ring, int64_t *start, uint32_t format, uint32_t width, uint32_t height);
void rd_render_timestamp_emit(struct fd_ringbuffer *ring, struct fd_bo *bo, unsigned offset);
bool rd_resolve_box_fits(VkExtent3D limit, VkOffset3D offset, VkExtent3D size);
VkResult rd_resolve_draw_indirect(struct rd_device *device, struct rd_draw *draw);
void rd_submit_classify_render(struct rd_device *device, struct fd_submit *submit, const struct rd_render *render, struct fd_bo *counters);

#endif /* RD_GRAPHICS_INTERNAL_H */
