/* GPU-free tests of the actual Radish mapping bodies, with BO/cache mocks. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

struct rd_device { void *pipe; };
struct rd_memory {
   struct { VkDeviceSize size; } vk;
   void *bo, *map;
   VkDeviceSize map_offset, map_end;
   bool cached;
};
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define FD_BO_PREP_READ 1
#define FD_BO_PREP_WRITE 2
#define RD_MIN_MEMORY_MAP_ALIGNMENT 64
_Alignas(RD_MIN_MEMORY_MAP_ALIGNMENT) static uint8_t storage[256];
static int prep_result;
static unsigned flush_count, invalidate_count;
static void *last_address;
static VkDeviceSize last_size;
static int fd_bo_cpu_prep(void *bo, void *pipe, unsigned flags) { return prep_result; }
static void *fd_bo_map(void *bo) { return storage; }
static void util_flush_range(void *address, VkDeviceSize size)
{ flush_count++; last_address = address; last_size = size; }
static void util_flush_inval_range(void *address, VkDeviceSize size)
{ invalidate_count++; last_address = address; last_size = size; }
#include "mapping_under_test.h"

int main(void)
{
   struct rd_device device = {0};
   struct rd_memory memory = {.vk.size = sizeof(storage), .cached = true};
   VkDevice d = (VkDevice)(uintptr_t)&device;
   VkDeviceMemory m = (VkDeviceMemory)(uintptr_t)&memory;
   VkMemoryMapInfo map = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO, .memory = m,
                         .offset = 64, .size = 128};
   VkMemoryUnmapInfo unmap = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO, .memory = m};
   void *out = NULL;
   assert(rd_UnmapMemory2(d, &unmap) == VK_ERROR_MEMORY_MAP_FAILED);
   map.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(!memory.map);
   map.flags = 0;
   map.offset = 65;
   assert(rd_MapMemory2(d, &map, &out) == VK_SUCCESS);
   assert(out == storage + 65 && memory.map_offset == 65 && memory.map_end == 193);
   assert(((uintptr_t)out - map.offset) % RD_MIN_MEMORY_MAP_ALIGNMENT == 0);
   assert(rd_UnmapMemory2(d, &unmap) == VK_SUCCESS);
   map.offset = 64;
   prep_result = -1;
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   prep_result = 0;
   map.size = 0;
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(!memory.map);
   map.size = 128;
   assert(rd_MapMemory2(d, &map, &out) == VK_SUCCESS);
   assert(out == storage + 64 && memory.map == storage);
   assert(memory.map_offset == 64 && memory.map_end == 192);
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                               .memory = m, .offset = 128, .size = VK_WHOLE_SIZE};
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_SUCCESS);
   assert(flush_count == 1 && last_address == storage + 128 && last_size == 64);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_SUCCESS);
   assert(invalidate_count == 1 && last_address == storage + 128 && last_size == 64);
   range.size = 0;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   range.offset = 0;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   range.offset = 128;
   range.size = 65;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   unmap.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
   assert(rd_UnmapMemory2(d, &unmap) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(memory.map == storage && memory.map_end == 192);
   unmap.flags = 0;
   assert(rd_UnmapMemory2(d, &unmap) == VK_SUCCESS);
   assert(!memory.map && !memory.map_offset && !memory.map_end);
   assert(rd_UnmapMemory2(d, &unmap) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   map.size = VK_WHOLE_SIZE;
   assert(rd_MapMemory2(d, &map, &out) == VK_SUCCESS);
   assert(memory.map_end == sizeof(storage));
   assert(rd_UnmapMemory2(d, &unmap) == VK_SUCCESS);
   map.offset = 64;
   map.size = 0;
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(!memory.map);
   map.size = VK_WHOLE_SIZE;
   map.offset = sizeof(storage);
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   map.offset = 64;
   map.size = sizeof(storage);
   assert(rd_MapMemory2(d, &map, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   map.size = 128;
   memory.cached = false;
   assert(rd_MapMemory2(d, &map, &out) == VK_SUCCESS);
   range.offset = 128;
   range.size = 64;
   unsigned flushes = flush_count, invalidations = invalidate_count;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_SUCCESS);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_SUCCESS);
   assert(flush_count == flushes && invalidate_count == invalidations);
   range.offset = 0;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_UnmapMemory2(d, &unmap) == VK_SUCCESS);
   range.offset = 128;
   assert(rd_FlushMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   assert(rd_InvalidateMappedMemoryRanges(d, 1, &range) == VK_ERROR_MEMORY_MAP_FAILED);
   return 0;
}
