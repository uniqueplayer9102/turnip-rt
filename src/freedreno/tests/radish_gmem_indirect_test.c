/* SPDX-License-Identifier: MIT */
/* GMEM eligibility: indirect draws are CPU-resolved and accepted. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
struct list_head { struct list_head *next, *prev; };
static bool list_is_empty(const struct list_head *h) { return h->next == h; }
struct util_dynarray { void *data; unsigned size, capacity; };
static void *grow_bytes(struct util_dynarray *array, unsigned bytes)
{
   unsigned size = array->size + bytes;
   if (size > array->capacity) {
      void *data = realloc(array->data, size);
      assert(data);
      array->data = data; array->capacity = size;
   }
   void *out = (char *)array->data + array->size;
   array->size = size;
   return out;
}
#define util_dynarray_grow(a, type, n) grow_bytes((a), sizeof(type) * (n))
#define util_dynarray_num_elements(a, type) ((size_t)(a)->size / sizeof(type))
#define util_dynarray_begin(a) ((a)->data)
#define util_dynarray_foreach(a, type, v) \
   for (type *v = (type *)(a)->data; v < (type *)((char *)(a)->data + (a)->size); v++)

struct fd_bo { uint64_t handle; };
struct rd_memory { struct fd_bo *bo; };
struct rd_buffer {
   struct { VkDeviceSize size; } vk;
   struct rd_memory *memory;
   VkDeviceSize offset;
};
struct vk_image { VkSampleCountFlags samples; };
struct rd_image { struct vk_image vk; struct rd_memory *memory; };
struct vk_image_view { VkImage image; VkFormat format; };
struct rd_image_view { struct vk_image_view vk; };
struct rd_nir_resource_binding { VkDescriptorType type; };
struct rd_nir_resource_usage { uint64_t descriptors; };
struct rd_pipeline;
struct rd_gfx_shader { struct rd_pipeline *res; };
struct rd_gfx_pipeline { struct rd_gfx_shader vs, fs; };
struct rd_pipeline {
   uint32_t resource_count;
   struct rd_nir_resource_binding resources[2];
   struct rd_nir_resource_usage resource_usage;
   struct rd_gfx_pipeline *gfx;
};
struct rd_draw {
   bool indexed, barrier;
   struct rd_buffer *index_buffer, *indirect;
   VkDeviceSize indirect_offset;
   void *occlusion_pool;
   struct rd_pipeline *pipeline;
};
struct rd_render_attachment {
   struct rd_image_view *view;
   VkAttachmentLoadOp load;
   VkAttachmentStoreOp store;
   bool load_none, store_none;
};
struct rd_render {
   struct util_dynarray draws, queries;
   struct rd_render_attachment color[8], depth, stencil;
   uint32_t color_count, layers, view_mask;
   VkSampleCountFlags samples;
   bool sysmem_none;
};
struct rd_device {
   struct list_head active_queries;
   bool gmem_size_valid;
   uint64_t gmem_size;
};

/* The FP16 conversion pass is opt-in (RADISH_GMEM_CONVERSION_PASS, default
 * off) and covered by its own tests; indirect eligibility does not depend
 * on it. */
static bool rd_gmem_conversion_supported(const struct rd_render *render)
{
   (void)render;
   return false;
}
static bool rd_gmem_enabled(const struct rd_device *device)
{
   (void)device;
   return true;
}
static int64_t debug_get_option_gmem_min_draws(void) { return 1; }

#include "gmem_indirect_under_test.h"

static struct rd_device device;
static struct rd_render render;
static struct fd_bo bo;
static struct rd_memory memory = { .bo = &bo };
static struct rd_image image = { .vk.samples = VK_SAMPLE_COUNT_1_BIT, .memory = &memory };
static struct rd_image_view image_view = { .vk.image = (VkImage)(uintptr_t)&image };
static struct rd_pipeline pipeline;
static struct rd_gfx_pipeline gfx;
static struct rd_pipeline stage = { .gfx = &gfx };

static void reset(void)
{
   free(render.draws.data);
   render = (struct rd_render){0};
   render.color_count = 1;
   render.color[0].view = &image_view;
   render.color[0].load = VK_ATTACHMENT_LOAD_OP_LOAD;
   render.color[0].store = VK_ATTACHMENT_STORE_OP_STORE;
   render.samples = VK_SAMPLE_COUNT_1_BIT;
   render.layers = 1;
   render.draws.data = NULL;
   device.gmem_size_valid = true;
   device.gmem_size = 1 << 20;
   device.active_queries.next = device.active_queries.prev = &device.active_queries;
   pipeline.gfx = &gfx;
   stage.gfx = &gfx;
   stage.resource_count = 0;
   gfx.fs.res = &stage;
   gfx.vs.res = &stage;
}

static struct rd_draw *add_draw(void)
{
   struct rd_draw *draw = util_dynarray_grow(&render.draws, struct rd_draw, 1);
   *draw = (struct rd_draw){ .pipeline = &pipeline };
   return draw;
}

int main(void)
{
   /* Direct draws take GMEM. */
   reset();
   add_draw();
   assert(rd_execute_render_gmem_supported(&device, &render));

   /* Indirect draws are CPU-resolved on the GMEM path, like sysmem. */
   reset();
   struct rd_buffer indirect = { .vk.size = 64, .memory = &memory };
   struct rd_draw *ind = add_draw();
   ind->indirect = &indirect;
   assert(rd_execute_render_gmem_supported(&device, &render));

   /* The buffer's memory-binding offset does not reduce its logical size. */
   reset();
   struct rd_buffer suballocated = { .vk.size = 20, .memory = &memory, .offset = 64 };
   ind = add_draw();
   ind->indirect = &suballocated;
   assert(rd_execute_render_gmem_supported(&device, &render));

   /* A command offset is relative to the buffer and must be in range. */
   reset();
   ind = add_draw();
   ind->indirect = &indirect;
   ind->indirect_offset = 52;
   assert(!rd_execute_render_gmem_supported(&device, &render));

   /* Mixed direct and indirect draws still take GMEM. */
   reset();
   add_draw();
   ind = add_draw();
   ind->indirect = &indirect;
   assert(rd_execute_render_gmem_supported(&device, &render));

   /* Indexed indirect draws take GMEM with their bound index buffer. */
   reset();
   struct rd_buffer index = { .vk.size = 64, .memory = &memory };
   ind = add_draw();
   ind->indirect = &indirect;
   ind->indexed = true;
   ind->index_buffer = &index;
   assert(rd_execute_render_gmem_supported(&device, &render));

   /* An indirect buffer too small for one command falls back to sysmem. */
   reset();
   struct rd_buffer tiny = { .vk.size = 4, .memory = &memory };
   ind = add_draw();
   ind->indirect = &tiny;
   assert(!rd_execute_render_gmem_supported(&device, &render));

   /* An indirect buffer without backing memory falls back to sysmem. */
   reset();
   struct rd_buffer unbacked = { .vk.size = 64 };
   ind = add_draw();
   ind->indirect = &unbacked;
   assert(!rd_execute_render_gmem_supported(&device, &render));

   /* Unchanged gates: barriers and index buffers are still required. */
   reset();
   struct rd_draw *barrier = add_draw();
   barrier->barrier = true;
   assert(!rd_execute_render_gmem_supported(&device, &render));
   reset();
   struct rd_draw *indexed = add_draw();
   indexed->indexed = true;
   assert(!rd_execute_render_gmem_supported(&device, &render));

   printf("GMEM_INDIRECT PASS: indirect draws eligible; invalid buffers fall back\n");
   return 0;
}
