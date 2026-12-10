/* SPDX-License-Identifier: MIT */
/* Exercise the actual sampler creation body with a mock Mesa initializer. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

struct rd_device { struct { struct { bool samplerYcbcrConversion; } enabled_features; } vk; };
struct vk_ycbcr_conversion { struct { VkFilter chroma_filter; } state; };
struct rd_sampler { int vk; int state; };
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define vk_find_struct_const(next, type) ((const VkSamplerYcbcrConversionInfo *)0)
#define debug_get_bool_option(...) false
static struct rd_sampler sampler;
static VkSamplerCreateInfo seen_create, seen_state;
static void *vk_sampler_create(void *device, const VkSamplerCreateInfo *info,
                               const VkAllocationCallbacks *alloc, size_t size)
{
   (void)device; (void)alloc; (void)size;
   seen_create = *info;
   return &sampler;
}
static void vk_sampler_state_init(int *state, const VkSamplerCreateInfo *info)
{
   (void)state;
   seen_state = *info;
}
static VkSampler rd_sampler_to_handle(struct rd_sampler *value)
{ return (VkSampler)(uintptr_t)value; }
#include "sampler_create_under_test.h"

int main(void)
{
   struct rd_device device = {0};
   VkDevice handle = (VkDevice)(uintptr_t)&device;
   VkSampler out;
   VkSamplerCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      .borderColor = VK_BORDER_COLOR_MAX_ENUM,
      .compareOp = VK_COMPARE_OP_MAX_ENUM,
   };
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_SUCCESS);
   assert(out == rd_sampler_to_handle(&sampler));
   assert(info.borderColor == VK_BORDER_COLOR_MAX_ENUM && info.compareOp == VK_COMPARE_OP_MAX_ENUM);
   assert(seen_create.borderColor == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
   assert(seen_state.borderColor == seen_create.borderColor);
   assert(seen_state.compareOp == VK_COMPARE_OP_NEVER);
   info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_WHITE;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_SUCCESS);
   assert(seen_create.borderColor == VK_BORDER_COLOR_INT_OPAQUE_WHITE);
   info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
   info.borderColor = VK_BORDER_COLOR_MAX_ENUM;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(out == VK_NULL_HANDLE);
   info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
   info.compareEnable = true;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_ERROR_FEATURE_NOT_PRESENT);
   info.compareOp = VK_COMPARE_OP_LESS;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_SUCCESS);
   assert(seen_create.compareOp == VK_COMPARE_OP_LESS &&
          seen_create.borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK);
   info.borderColor = (VkBorderColor)-1;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_ERROR_FEATURE_NOT_PRESENT);
   info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
   info.compareOp = (VkCompareOp)-1;
   assert(rd_CreateSampler(handle, &info, NULL, &out) == VK_ERROR_FEATURE_NOT_PRESENT);
   return 0;
}
