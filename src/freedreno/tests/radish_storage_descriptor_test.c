/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#define FALLTHROUGH __attribute__((fallthrough))
#define RD_MAX_STORAGE_BUFFER_RANGE (128u * 1024u * 1024u)
#define RD_MAX_UNIFORM_BUFFER_RANGE 16384u
struct vk_buffer_view { VkFormat format; };
struct rd_buffer_view { struct vk_buffer_view vk; };
struct rd_image_view { struct { VkFormat format; } vk; bool ycbcr; };
struct rd_memory { int unused; };
struct rd_buffer {
   struct { VkDeviceSize size; } vk;
   struct rd_memory *memory;
};
struct rd_descriptor {
   VkDescriptorType type;
   struct rd_buffer_view *buffer_view;
   struct rd_image_view *image_view;
   struct rd_buffer *buffer;
   struct rd_memory *memory;
   VkDeviceSize offset, range;
   bool has_sampler;
};

static unsigned plane_calls;
static bool last_require_pitch;
static bool rd_descriptor_plane_ready(const struct rd_descriptor *descriptor,
                                      uint32_t plane, bool require_native_pitch)
{
   (void)descriptor;
   assert(plane == 0);
   plane_calls++;
   last_require_pitch = require_native_pitch;
   return true;
}
static bool rd_shader_format_supported(VkFormat format)
{
   return format != VK_FORMAT_R8_UNORM;
}
static bool vk_format_is_depth_or_stencil(VkFormat format) { (void)format; return false; }
static bool vk_format_is_compressed(VkFormat format) { (void)format; return false; }
static bool vk_format_is_srgb(VkFormat format) { (void)format; return false; }
static uint32_t vk_format_get_plane_count(VkFormat format)
{
   (void)format;
   return 1;
}
#include "storage_descriptor_under_test.h"

int main(void)
{
   struct rd_memory memory = {0};
   struct rd_buffer buffer = { .vk.size = RD_MAX_STORAGE_BUFFER_RANGE + 1, .memory = &memory };
   struct rd_descriptor range = {
      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .buffer = &buffer,
      .range = RD_MAX_STORAGE_BUFFER_RANGE,
   };
   assert(rd_descriptor_ready(&range, false));
   range.range++;
   assert(!rd_descriptor_ready(&range, false));
   range.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   range.range = RD_MAX_UNIFORM_BUFFER_RANGE;
   assert(rd_descriptor_ready(&range, false));
   range.range++;
   assert(!rd_descriptor_ready(&range, false));
   range.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   range.range = RD_MAX_UNIFORM_BUFFER_RANGE + 1;
   assert(!rd_descriptor_ready(&range, false));

   struct rd_buffer_view view = { .vk.format = VK_FORMAT_R8_UNORM };
   struct rd_descriptor descriptor = {
      .type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
      .buffer_view = &view,
   };

   /* Sampled-only R8 is rejected before any resource construction. */
   assert(!rd_descriptor_ready(&descriptor, false));
   assert(!plane_calls);

   /* The same view is valid for a uniform texel buffer. */
   descriptor.type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
   assert(rd_descriptor_ready(&descriptor, true));
   assert(plane_calls == 1 && last_require_pitch);

   /* A supported storage format follows the normal resource path. */
   descriptor.type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
   view.vk.format = VK_FORMAT_R32_UINT;
   assert(rd_descriptor_ready(&descriptor, false));
   assert(plane_calls == 2 && !last_require_pitch);

   /* Storage texel descriptors always require a buffer view. */
   descriptor.buffer_view = NULL;
   assert(!rd_descriptor_ready(&descriptor, false));
   assert(plane_calls == 2);

   /* Match the raw storage path: A2B maps to R10G10B10A2 and is
    * implemented; A2R maps to B10G10R10A2 and is rejected. */
   assert(!rd_storage_shader_format_supported(VK_FORMAT_A2R10G10B10_UNORM_PACK32));
   assert(!rd_storage_shader_format_supported(VK_FORMAT_A2R10G10B10_UINT_PACK32));
   assert(rd_storage_shader_format_supported(VK_FORMAT_A2B10G10R10_UNORM_PACK32));
   assert(rd_storage_shader_format_supported(VK_FORMAT_A2B10G10R10_UINT_PACK32));
   const VkFormat rgba8888[] = {
      VK_FORMAT_A8B8G8R8_UNORM_PACK32,
      VK_FORMAT_A8B8G8R8_SNORM_PACK32,
      VK_FORMAT_A8B8G8R8_UINT_PACK32,
      VK_FORMAT_A8B8G8R8_SINT_PACK32,
   };
   for (unsigned i = 0; i < sizeof(rgba8888) / sizeof(rgba8888[0]); i++)
      assert(!rd_storage_shader_format_supported(rgba8888[i]));
   assert(!rd_storage_shader_format_supported(VK_FORMAT_A8B8G8R8_SRGB_PACK32));
   return 0;
}
