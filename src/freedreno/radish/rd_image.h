#ifndef RD_IMAGE_H
#define RD_IMAGE_H

#include "vk_image.h"
#include "fdl/freedreno_layout.h"
#include "vk_buffer_view.h"
#include "vk_sampler.h"

#define RD_IMAGE_MAX_2D_SIZE 8192
#define RD_IMAGE_MAX_LEVELS 14
#define RD_IMAGE_MAX_SIZE (UINT32_MAX - 4095ull)

static inline bool
rd_texture_array_pitch_fits(VkDeviceSize pitch)
{
   return pitch <= (0x3fffull << 12) && !(pitch & 0xfffull);
}

struct rd_device;
struct rd_memory;
struct rd_buffer;
struct rd_command_buffer;
struct rd_submit_window;

struct rd_image_level {
   VkDeviceSize offset, row_pitch, depth_pitch, array_pitch, size;
};

struct rd_image_plane {
   struct fdl_layout native_layout;
   struct rd_image_level levels[RD_IMAGE_MAX_LEVELS];
};

struct rd_image {
   struct vk_image vk;
   struct rd_memory *memory;
   VkDeviceSize memory_offset, size;
   uint32_t texel_size;
   struct fdl_layout native_layout;
   struct rd_image_level levels[RD_IMAGE_MAX_LEVELS];
   struct rd_image_plane extra_planes[2];
};

struct rd_image_view {
   struct vk_image_view vk;
   uint32_t plane;
   bool ycbcr;
   struct vk_ycbcr_conversion_state conversion;
};
struct rd_buffer_view { struct vk_buffer_view vk; };
struct rd_sampler {
   struct vk_sampler vk;
   struct vk_sampler_state state;
};

struct rd_image_transfer {
   struct rd_image *src_image, *dst_image;
   struct rd_buffer *src_buffer, *dst_buffer;
   VkDeviceSize src_offset, dst_offset;
   VkDeviceSize src_row_pitch, dst_row_pitch;
   VkDeviceSize src_slice_pitch, dst_slice_pitch;
   VkDeviceSize row_bytes;
   uint32_t rows, slices, texel_size, copy_mask;
   /* Byte-lane copy: when lane_step is set, row_bytes counts single bytes
    * taken every src_step bytes from src_lane and written every dst_step
    * bytes at dst_lane (the stencil byte of D24_UNORM_S8_UINT). */
   uint8_t lane_step, src_step, dst_step, src_lane, dst_lane;
   uint8_t clear[16];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(rd_image, vk.base, VkImage, VK_OBJECT_TYPE_IMAGE)
VK_DEFINE_NONDISP_HANDLE_CASTS(rd_image_view, vk.base, VkImageView, VK_OBJECT_TYPE_IMAGE_VIEW)
VK_DEFINE_NONDISP_HANDLE_CASTS(rd_buffer_view, vk.base, VkBufferView, VK_OBJECT_TYPE_BUFFER_VIEW)
VK_DEFINE_NONDISP_HANDLE_CASTS(rd_sampler, vk.base, VkSampler, VK_OBJECT_TYPE_SAMPLER)

VkResult rd_execute_image_transfer(struct rd_device *device,
                                   const struct rd_image_transfer *transfer,
                                   bool clear, struct rd_submit_window *window);
bool rd_image_copy_gpu_supported(struct rd_device *device,
                                  const struct rd_image_transfer *transfer,
                                  bool small_copies);
bool rd_image_copy_side(const struct rd_image_transfer *transfer, bool source,
                        struct rd_memory **memory, VkDeviceSize *offset, VkDeviceSize *size);
struct fd_bo;
void rd_image_copy_bos(const struct rd_image_transfer *transfer, struct fd_bo *bos[2]);
bool rd_image_barrier_valid(const VkImageMemoryBarrier2 *barrier);
bool rd_image_required_vertex_buffer(VkFormat format);
bool rd_ycbcr_format_supported(VkFormat format);
const struct rd_image_level *rd_image_plane_level(const struct rd_image *image,
                                                 uint32_t plane, uint32_t level);
const struct fdl_layout *rd_image_plane_native(const struct rd_image *image, uint32_t plane);
#endif
