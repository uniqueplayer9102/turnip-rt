/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <vulkan/vulkan_core.h>
struct rd_memory { void *map; VkDeviceSize map_offset, map_end; };
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "audit_unmap_under_test.h"
#pragma GCC diagnostic pop
int main(void)
{
   struct rd_memory memory = {0};
   VkMemoryUnmapInfo info = { .memory = (VkDeviceMemory)(uintptr_t)&memory };
   assert(rd_UnmapMemory2(VK_NULL_HANDLE, &info) == VK_ERROR_MEMORY_MAP_FAILED);
   memory.map = &memory;
   memory.map_offset = 4;
   memory.map_end = 8;
   info.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
   assert(rd_UnmapMemory2(VK_NULL_HANDLE, &info) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(memory.map && memory.map_offset == 4 && memory.map_end == 8);
   info.flags = 0;
   assert(rd_UnmapMemory2(VK_NULL_HANDLE, &info) == VK_SUCCESS);
   assert(!memory.map && !memory.map_offset && !memory.map_end);
   assert(rd_UnmapMemory2(VK_NULL_HANDLE, &info) == VK_ERROR_MEMORY_MAP_FAILED);
   return 0;
}
