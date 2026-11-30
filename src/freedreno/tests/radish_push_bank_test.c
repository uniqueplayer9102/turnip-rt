#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define RD_MAX_SETS 4
#define BLAKE3_OUT_LEN 32
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define VK_FROM_HANDLE(t, n, h) struct t *n = (struct t *)(uintptr_t)(h)
struct vk_descriptor_set_layout { uint32_t flags, refs; uint8_t blake3[32]; };
struct rd_binding { uint32_t slot, count; VkDescriptorType type; };
struct rd_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t descriptor_count, binding_count;
   struct rd_binding bindings[2];
};
struct rd_descriptor { VkDescriptorType type; uint32_t value; };
struct rd_descriptor_set {
   struct rd_descriptor_set *push_next;
   struct rd_set_layout *layout;
   struct { uint64_t serial, generation; } version;
   struct rd_descriptor descriptors[];
};
struct vk_pipeline_layout {
   uint32_t set_count;
   struct vk_descriptor_set_layout *set_layouts[4];
   uint8_t compatibility[4][32];
};
struct vk_device { uint32_t unused; };
struct rd_device { struct vk_device vk; uint64_t serial; };
struct vk_command_pool { int alloc; };
struct rd_bind_state {
   struct rd_descriptor_set *sets[4];
   uint8_t set_compatibility[4][4][32];
};
struct rd_command_buffer {
   struct {
      struct { struct vk_device *device; } base;
      struct vk_command_pool *pool;
      VkResult error;
   } vk;
   struct rd_bind_state bind[2];
   struct rd_descriptor_set *push_descriptor_sets;
};
static bool fail_alloc;
static unsigned allocations, frees;
static void *vk_object_zalloc(struct vk_device *device, int *alloc, size_t size, VkObjectType type)
{
   (void)device; (void)alloc; (void)type;
   if (fail_alloc) return NULL;
   allocations++;
   return calloc(1, size);
}
static void vk_object_free(struct vk_device *device, int *alloc, void *set)
{
   (void)device; (void)alloc; frees++; free(set);
}
static void vk_descriptor_set_layout_ref(struct vk_descriptor_set_layout *layout) { layout->refs++; }
static void vk_descriptor_set_layout_unref(struct vk_device *device, struct vk_descriptor_set_layout *layout)
{
   (void)device; assert(layout->refs); layout->refs--;
}
static void rd_descriptor_set_init_version(struct rd_device *device, struct rd_descriptor_set *set)
{
   set->version.serial = ++device->serial;
}
#define rd_set_error(vk, result) ((vk)->error = (result))
#define rd_descriptor_set_to_handle(s) ((VkDescriptorSet)(uintptr_t)(s))
#define rd_command_buffer_to_handle(c) ((VkCommandBuffer)(uintptr_t)(c))
static void rd_layout_compatibility(struct vk_pipeline_layout *layout, uint8_t hashes[4][32])
{
   memcpy(hashes, layout->compatibility, sizeof(layout->compatibility));
}
static void rd_CmdBindDescriptorSets(VkCommandBuffer handle, VkPipelineBindPoint point,
                                    VkPipelineLayout layout_handle, uint32_t index, uint32_t count,
                                    const VkDescriptorSet *sets, uint32_t dynamic_count,
                                    const uint32_t *offsets)
{
   (void)offsets; assert(count == 1 && !dynamic_count);
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(vk_pipeline_layout, layout, layout_handle);
   struct rd_bind_state *bound = &command->bind[point == VK_PIPELINE_BIND_POINT_GRAPHICS];
   bound->sets[index] = (struct rd_descriptor_set *)(uintptr_t)(sets[0]);
   memcpy(bound->set_compatibility[index], layout->compatibility, sizeof(layout->compatibility));
}
#include "push_bank_under_test.h"

int main(void)
{
   struct rd_device device = {0};
   struct vk_command_pool pool = {0};
   struct rd_command_buffer cmd = { .vk = { .base.device = &device.vk, .pool = &pool } };
   struct rd_set_layout set_layout = { .vk.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
      .descriptor_count = 2, .binding_count = 1,
      .bindings = {{ .count = 2, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER }} };
   struct vk_pipeline_layout layout = { .set_count = 1, .set_layouts = {&set_layout.vk} };
   VkPipelineLayout handle = (VkPipelineLayout)(uintptr_t)&layout;
   struct rd_descriptor_set *first = rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_COMPUTE, handle, 0);
   assert(first && first->descriptors[0].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   first->descriptors[0].value = 11;
   first->descriptors[1].value = 22;
   /* A dispatch retains first. The next push must copy it, never modify it. */
   struct rd_descriptor_set *second = rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_COMPUTE, handle, 0);
   assert(second && second != first && second->version.serial != first->version.serial);
   assert(second->descriptors[0].value == 11 && second->descriptors[1].value == 22);
   second->descriptors[0].value = 33;
   assert(first->descriptors[0].value == 11 && second->descriptors[1].value == 22);
   struct rd_descriptor_set *graphics = rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, handle, 0);
   assert(graphics && !graphics->descriptors[0].value);
   assert(cmd.bind[0].sets[0] == second);
   layout.compatibility[0][0] = 1;
   struct rd_descriptor_set *disturbed = rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_COMPUTE, handle, 0);
   assert(disturbed && !disturbed->descriptors[0].value);
   fail_alloc = true;
   assert(!rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_COMPUTE, handle, 0));
   assert(cmd.vk.error == VK_ERROR_OUT_OF_HOST_MEMORY && cmd.bind[0].sets[0] == disturbed);
   fail_alloc = false;
   assert(!rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_COMPUTE, handle, 1));
   assert(!rd_push_descriptor_bank(&cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, handle, 0));
   rd_free_push_descriptor_banks(&cmd);
   assert(!cmd.push_descriptor_sets && allocations == frees && set_layout.vk.refs == 0);
   return 0;
}
