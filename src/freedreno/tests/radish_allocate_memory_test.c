/* SPDX-License-Identifier: MIT */
/* GPU-free cached-allocation checks using the real Radish function body. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define align64(v, a) (((v) + (a) - 1) & ~((uint64_t)(a) - 1))
enum test_struct_type {
   TEST_MEMORY_ALLOCATE_FLAGS_INFO,
   TEST_IMPORT_MEMORY_FD_INFO_KHR,
   TEST_WSI_MEMORY_ALLOCATE_INFO_MESA,
};
#define vk_find_struct_const(pnext, type) test_find_struct(pnext, TEST_##type)
#define rd_memory_to_handle(memory) ((VkDeviceMemory)(uintptr_t)(memory))
#define FD_BO_HINT_BUFFER 1u
#define FD_BO_SHARED 2u
#define MSM_BO_CACHED 4u
#define NO_CACHE 7

struct fd_bo { unsigned bo_reuse; };
struct rd_physical_device { int vk; bool has_cached_memory; };
struct wsi_memory_allocate_info { bool implicit_sync, dma_buf_sync_file; };
struct rd_device {
   struct { void *physical; } vk;
   void *fd;
};
struct rd_memory {
   struct {
      VkDeviceSize size;
      VkExternalMemoryHandleTypeFlags export_handle_types;
   } vk;
   struct fd_bo *bo;
   bool cached;
};

static struct rd_memory memory;
static struct fd_bo bo;
static uint8_t mapping[4096];
static int gem_new_result, close_fd = -1, gem_close_fd = -1;
static unsigned gem_close_calls, destroy_calls, bo_delete_calls, flush_calls;
static uint32_t gem_close_handle;
static bool from_handle_fails, map_fails, import_fails;
static VkDeviceSize flushed_size, bo_size;

static struct rd_memory *vk_device_memory_create(void *device,
   const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, size_t size)
{
   (void)device; (void)allocator;
   assert(size == sizeof(memory));
   memset(&memory, 0, sizeof(memory));
   memory.vk.size = info->allocationSize;
   return &memory;
}

static void vk_device_memory_destroy(void *device, const VkAllocationCallbacks *allocator,
                                     void *memory)
{
   (void)device; (void)allocator; (void)memory;
   destroy_calls++;
}

static struct fd_bo *fd_bo_from_dmabuf(void *fd, int dmabuf)
{
   assert(fd == (void *)(uintptr_t)5 && dmabuf == 43);
   return import_fails ? NULL : &bo;
}

static uint32_t fd_bo_size(struct fd_bo *object)
{
   assert(object == &bo);
   return bo_size;
}

static void fd_bo_del(struct fd_bo *bo)
{
   (void)bo;
   bo_delete_calls++;
}

static int test_close(int fd)
{
   close_fd = fd;
   return 0;
}
#define close test_close

static int msm_common_gem_new(int fd, uint64_t size, uint32_t flags, uint32_t *handle)
{
   (void)fd;
   assert(size == sizeof(mapping) && flags == MSM_BO_CACHED);
   if (gem_new_result)
      return gem_new_result;
   *handle = 77;
   return 0;
}

static int msm_common_gem_close(int fd, uint32_t handle)
{
   gem_close_fd = fd;
   gem_close_handle = handle;
   gem_close_calls++;
   return 0;
}

static int fd_device_fd(void *fd) { return fd == (void *)(uintptr_t)5 ? 5 : -1; }

static struct fd_bo *fd_bo_from_handle(void *fd, uint32_t handle, uint32_t size)
{
   assert(fd == (void *)(uintptr_t)5 && handle == 77 && size == sizeof(mapping));
   if (from_handle_fails) {
      /* Match freedreno_bo.c: the callee closes the GEM handle on failure. */
      msm_common_gem_close((int)(uintptr_t)fd, handle);
      return NULL;
   }
   return &bo;
}

static struct fd_bo *fd_bo_new(void *fd, uint32_t size, unsigned flags, const char *name)
{
   (void)fd; (void)size; (void)flags; (void)name;
   return &bo;
}

static void *fd_bo_map(struct fd_bo *bo)
{
   assert(bo);
   return map_fails ? NULL : mapping;
}

static void util_flush_range(void *map, VkDeviceSize size)
{
   assert(map == mapping);
   flushed_size = size;
   flush_calls++;
}

static const void *test_find_struct(const void *pnext, enum test_struct_type type)
{
   if (!pnext || type == TEST_WSI_MEMORY_ALLOCATE_INFO_MESA)
      return NULL;
   const VkBaseInStructure *base = pnext;
   VkStructureType expected = type == TEST_MEMORY_ALLOCATE_FLAGS_INFO ?
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO :
      VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
   return base->sType == expected ? pnext : NULL;
}

#include "allocate_memory_under_test.h"

static void reset_mocks(void)
{
   memset(&bo, 0, sizeof(bo));
   gem_new_result = 0;
   close_fd = gem_close_fd = -1;
   gem_close_calls = destroy_calls = bo_delete_calls = flush_calls = 0;
   gem_close_handle = 0;
   from_handle_fails = map_fails = import_fails = false;
   flushed_size = 0;
   bo_size = sizeof(mapping);
}

int main(void)
{
   struct rd_physical_device physical = { .has_cached_memory = true };
   struct rd_device device = { .vk.physical = &physical.vk, .fd = (void *)(uintptr_t)5 };
   VkMemoryAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = 64, .memoryTypeIndex = 1,
   };
   VkDeviceMemory out = (VkDeviceMemory)(uintptr_t)1;

   reset_mocks();
   gem_new_result = -1;
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) ==
          VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(out == VK_NULL_HANDLE && destroy_calls == 1 && !gem_close_calls);

   reset_mocks();
   from_handle_fails = true;
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) ==
          VK_ERROR_OUT_OF_DEVICE_MEMORY);
   assert(out == VK_NULL_HANDLE && destroy_calls == 1);
   assert(gem_close_calls == 1 && gem_close_fd == 5 && gem_close_handle == 77);
   assert(!bo_delete_calls);

   reset_mocks();
   map_fails = true;
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) ==
          VK_ERROR_OUT_OF_HOST_MEMORY);
   assert(out == VK_NULL_HANDLE && destroy_calls == 1 && bo_delete_calls == 1);
   assert(!flush_calls && !gem_close_calls);

   reset_mocks();
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) == VK_SUCCESS);
   assert(out == rd_memory_to_handle(&memory) && memory.bo == &bo && memory.cached);
   assert(bo.bo_reuse == NO_CACHE && flush_calls == 1 && flushed_size == sizeof(mapping));
   assert(!gem_close_calls && !destroy_calls && !bo_delete_calls);

   /* The extension accepts priority hints at either end of the range and
    * the default; the backend deliberately uses the same policy for all. */
   VkMemoryPriorityAllocateInfoEXT priority = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
   };
   const float priorities[] = {0.0f, 0.5f, 1.0f};
   info.pNext = &priority;
   info.memoryTypeIndex = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(priorities); i++) {
      reset_mocks();
      priority.priority = priorities[i];
      assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) == VK_SUCCESS);
      assert(out == rd_memory_to_handle(&memory) && memory.bo == &bo && !memory.cached);
   }

   VkImportMemoryFdInfoKHR import = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      .fd = 43,
   };
   info.pNext = &import;
   info.memoryTypeIndex = 0;

   reset_mocks();
   import_fails = true;
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) ==
          VK_ERROR_INVALID_EXTERNAL_HANDLE);
   assert(out == VK_NULL_HANDLE && destroy_calls == 1);
   assert(close_fd == -1 && !bo_delete_calls);

   reset_mocks();
   bo_size = 32;
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) ==
          VK_ERROR_INVALID_EXTERNAL_HANDLE);
   assert(out == VK_NULL_HANDLE && destroy_calls == 1 && bo_delete_calls == 1);
   assert(close_fd == -1);

   reset_mocks();
   assert(rd_AllocateMemory((VkDevice)(uintptr_t)&device, &info, NULL, &out) == VK_SUCCESS);
   assert(out == rd_memory_to_handle(&memory) && memory.bo == &bo && !memory.cached);
   assert(close_fd == 43 && bo.bo_reuse == NO_CACHE);
   assert(!destroy_calls && !bo_delete_calls && !flush_calls);
   return 0;
}
