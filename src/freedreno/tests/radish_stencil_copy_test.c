/* SPDX-License-Identifier: MIT */
/* Exercise GPU-free compressed-block and D24S8 transfer copies. */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define FD_BO_PREP_READ 1u
#define FD_BO_PREP_WRITE 2u
#define FD_BO_PREP_NOSYNC 4u

struct fd_bo { int unused; };
struct rd_device { void *pipe; };
struct rd_submit_window { int unused; };
struct rd_image { int unused; };
struct rd_buffer { int unused; };
struct rd_memory {
   struct { VkDeviceSize size; } vk;
   struct fd_bo *bo;
   bool cached;
};
struct rd_image_transfer {
   struct rd_image *src_image, *dst_image;
   struct rd_buffer *src_buffer, *dst_buffer;
   VkDeviceSize src_offset, dst_offset;
   VkDeviceSize src_row_pitch, dst_row_pitch, src_slice_pitch, dst_slice_pitch;
   VkDeviceSize row_bytes;
   uint32_t rows, slices, copy_mask, lane_step, texel_size;
   uint32_t src_step, dst_step, src_lane, dst_lane;
   uint8_t clear[16];
};

static struct fd_bo src_bo, dst_bo;
static struct rd_memory src_memory = { .vk.size = 128, .bo = &src_bo };
static struct rd_memory dst_memory = { .vk.size = 128, .bo = &dst_bo };
static struct rd_image src_image, dst_image;
static struct rd_buffer src_buffer, dst_buffer;
static uint8_t src_map[128], dst_map[128];

static bool rd_image_transfer_memory(struct rd_image *image, struct rd_buffer *buffer,
   struct rd_memory **memory, VkDeviceSize *offset, VkDeviceSize *size)
{
   bool source = image == &src_image || buffer == &src_buffer;
   assert(source || image == &dst_image || buffer == &dst_buffer);
   *memory = source ? &src_memory : &dst_memory;
   *offset = 0;
   *size = 128;
   return true;
}

static int fd_bo_cpu_prep(struct fd_bo *bo, void *pipe, unsigned flags)
{
   (void)bo; (void)pipe; (void)flags;
   return 0;
}

static void *fd_bo_map(struct fd_bo *bo)
{
   if (bo == &src_bo)
      return src_map;
   assert(bo == &dst_bo);
   return dst_map;
}

static bool rd_image_copy_gpu_supported(struct rd_device *device,
   const struct rd_image_transfer *transfer, bool small_copies)
{
   (void)device; (void)transfer; (void)small_copies;
   return false;
}

static VkResult rd_execute_gpu_image_copy(struct rd_device *device,
   const struct rd_image_transfer *transfer, struct rd_memory *src, struct rd_memory *dst,
   VkDeviceSize src_offset, VkDeviceSize dst_offset, struct rd_submit_window *window)
{
   (void)device; (void)transfer; (void)src; (void)dst;
   (void)src_offset; (void)dst_offset; (void)window;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static void rd_image_transfer_cache(struct rd_memory *memory, void *map, VkDeviceSize offset,
   const struct rd_image_transfer *transfer, bool dst, bool flush)
{
   (void)memory; (void)map; (void)offset; (void)transfer; (void)dst; (void)flush;
}

static uint64_t rd_image_clear_cpu(uint8_t *map, const struct rd_image_transfer *transfer)
{
   (void)map; (void)transfer;
   return 0;
}

static bool debug_get_option_cpu_image_clear_bulk(void) { return false; }
static bool debug_get_option_cpu_image_copy_bulk(void) { return false; }
static bool debug_get_option_cpu_image_copy_debug(void) { return false; }
static bool debug_get_option_cpu_image_clear_debug(void) { return false; }

#include "stencil_copy_under_test.h"

static void test_compressed_block_transfer(void)
{
   memset(src_map, 0xcd, sizeof(src_map));
   memset(dst_map, 0xcd, sizeof(dst_map));
   uint8_t expected[128];
   memset(expected, 0xcd, sizeof(expected));
   for (unsigned y = 0; y < 2; y++) {
      for (unsigned x = 0; x < 16; x++) {
         uint8_t value = 0x20 + y * 16 + x;
         src_map[4 + y * 24 + x] = value;
         expected[12 + y * 32 + x] = value;
      }
   }
   struct rd_image_transfer transfer = {
      .src_buffer = &src_buffer, .dst_image = &dst_image,
      .src_offset = 4, .dst_offset = 12,
      .src_row_pitch = 24, .dst_row_pitch = 32,
      .src_slice_pitch = 48, .dst_slice_pitch = 64,
      .row_bytes = 16, .rows = 2, .slices = 1,
   };
   struct rd_device device = {0};
   assert(rd_execute_image_transfer(&device, &transfer, false, NULL) == VK_SUCCESS);
   assert(!memcmp(dst_map, expected, sizeof(expected)));
}

static void test_image_to_buffer(void)
{
   memset(src_map, 0xcd, sizeof(src_map));
   memset(dst_map, 0xcd, sizeof(dst_map));
   uint8_t expected[128];
   memset(expected, 0xcd, sizeof(expected));
   for (uint32_t z = 0; z < 2; z++) {
      for (uint32_t y = 0; y < 2; y++) {
         for (uint32_t x = 0; x < 6; x++) {
            uint8_t stencil = 0x20 + z * 16 + y * 8 + x;
            src_map[z * 48 + y * 24 + x * 4 + 3] = stencil;
            expected[z * 12 + y * 6 + x] = stencil;
         }
      }
   }
   struct rd_image_transfer transfer = {
      .src_image = &src_image, .dst_buffer = &dst_buffer,
      .src_row_pitch = 24, .dst_row_pitch = 6,
      .src_slice_pitch = 48, .dst_slice_pitch = 12,
      .row_bytes = 6, .rows = 2, .slices = 2, .lane_step = 1,
      .src_step = 4, .dst_step = 1, .src_lane = 3, .dst_lane = 0,
   };
   struct rd_device device = {0};
   assert(rd_execute_image_transfer(&device, &transfer, false, NULL) == VK_SUCCESS);
   assert(!memcmp(dst_map, expected, sizeof(expected)));
}

static void test_buffer_to_image(void)
{
   memset(src_map, 0xcd, sizeof(src_map));
   memset(dst_map, 0xcd, sizeof(dst_map));
   uint8_t expected[128];
   memset(expected, 0xcd, sizeof(expected));
   for (uint32_t z = 0; z < 2; z++) {
      for (uint32_t y = 0; y < 2; y++) {
         for (uint32_t x = 0; x < 6; x++) {
            uint8_t stencil = 0x60 + z * 16 + y * 8 + x;
            src_map[z * 12 + y * 6 + x] = stencil;
            expected[z * 48 + y * 24 + x * 4 + 3] = stencil;
         }
      }
   }
   struct rd_image_transfer transfer = {
      .src_buffer = &src_buffer, .dst_image = &dst_image,
      .src_row_pitch = 6, .dst_row_pitch = 24,
      .src_slice_pitch = 12, .dst_slice_pitch = 48,
      .row_bytes = 6, .rows = 2, .slices = 2, .lane_step = 1,
      .src_step = 1, .dst_step = 4, .src_lane = 0, .dst_lane = 3,
   };
   struct rd_device device = {0};
   assert(rd_execute_image_transfer(&device, &transfer, false, NULL) == VK_SUCCESS);
   assert(!memcmp(dst_map, expected, sizeof(expected)));
}

static void test_depth_write_preserves_stencil(void)
{
   memset(src_map, 0xcd, sizeof(src_map));
   memset(dst_map, 0xcd, sizeof(dst_map));
   uint8_t expected[128];
   memset(expected, 0xcd, sizeof(expected));
   for (uint32_t z = 0; z < 2; z++) {
      for (uint32_t y = 0; y < 2; y++) {
         for (uint32_t x = 0; x < 6; x++) {
            unsigned offset = z * 48 + y * 24 + x * 4;
            uint32_t source = UINT32_C(0x44000000) | (z << 20) | (y << 16) | (x << 8) | 0x5a;
            uint32_t stencil = 0x80 + z * 16 + y * 8 + x;
            uint32_t target = (stencil << 24) | 0x00123456;
            uint32_t result = (target & UINT32_C(0xff000000)) |
                              (source & UINT32_C(0x00ffffff));
            memcpy(src_map + offset, &source, sizeof(source));
            memcpy(dst_map + offset, &target, sizeof(target));
            memcpy(expected + offset, &result, sizeof(result));
         }
      }
   }
   struct rd_image_transfer transfer = {
      .src_buffer = &src_buffer, .dst_image = &dst_image,
      .src_row_pitch = 24, .dst_row_pitch = 24,
      .src_slice_pitch = 48, .dst_slice_pitch = 48,
      .row_bytes = 24, .rows = 2, .slices = 2,
      .copy_mask = UINT32_C(0x00ffffff),
   };
   struct rd_device device = {0};
   assert(rd_execute_image_transfer(&device, &transfer, false, NULL) == VK_SUCCESS);
   assert(!memcmp(dst_map, expected, sizeof(expected)));
}

int main(void)
{
   test_compressed_block_transfer();
   test_image_to_buffer();
   test_buffer_to_image();
   test_depth_write_preserves_stencil();
   return 0;
}
