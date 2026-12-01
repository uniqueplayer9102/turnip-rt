/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
#define RD_MAX_SETS 4
#define RD_MAX_WORKGROUP_INVOCATIONS 256
struct rd_device { struct { struct { bool subgroupSizeControl, computeFullSubgroups; } enabled_features; } vk; };
struct vk_pipeline_layout { unsigned set_count; };
struct rd_pipeline { struct vk_pipeline_layout *layout; uint32_t logical_local_size[3]; };
static bool fail_alloc;
static VkResult compile_result;
#define vk_object_zalloc(...) (fail_alloc ? NULL : calloc(1, sizeof(struct rd_pipeline)))
#define vk_pipeline_layout_ref(layout) (layout)
#define rd_subgroup_stage_valid(stage, size, full) ((void)(stage), (void)(size), (void)(full), true)
#define rd_subgroup_workgroup_valid(...) true
#define rd_pipeline_cache_restore(...) false
#define rd_pipeline_cache_store(...) ((void)0)
#define rd_upload_pipeline(...) VK_SUCCESS
#define rd_compile_pipeline(...) compile_result
#define rd_destroy_pipeline(device, pipeline, allocator) free(pipeline)
#define rd_pipeline_to_handle(pipeline) ((VkPipeline)(uintptr_t)(pipeline))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "audit_compute_under_test.h"
#pragma GCC diagnostic pop
int main(void)
{
   struct rd_device device = {0};
   struct vk_pipeline_layout layout = {0};
   VkComputePipelineCreateInfo infos[2] = {
      {.layout = (VkPipelineLayout)(uintptr_t)&layout, .stage.stage = VK_SHADER_STAGE_COMPUTE_BIT},
      {.layout = (VkPipelineLayout)(uintptr_t)&layout, .stage.stage = VK_SHADER_STAGE_VERTEX_BIT},
   };
   VkPipeline out[2];
   fail_alloc = true;
   assert(rd_CreateComputePipelines((VkDevice)(uintptr_t)&device, VK_NULL_HANDLE, 2, infos, NULL, out)
          == VK_ERROR_OUT_OF_HOST_MEMORY);
   assert(!out[0] && !out[1]);
   fail_alloc = false; compile_result = VK_ERROR_OUT_OF_HOST_MEMORY;
   assert(rd_CreateComputePipelines((VkDevice)(uintptr_t)&device, VK_NULL_HANDLE, 2, infos, NULL, out)
          == VK_ERROR_OUT_OF_HOST_MEMORY);
   VkComputePipelineCreateInfo swap = infos[0]; infos[0] = infos[1]; infos[1] = swap;
   assert(rd_CreateComputePipelines((VkDevice)(uintptr_t)&device, VK_NULL_HANDLE, 2, infos, NULL, out)
          == VK_ERROR_OUT_OF_HOST_MEMORY);
   compile_result = VK_SUCCESS;
   assert(rd_CreateComputePipelines((VkDevice)(uintptr_t)&device, VK_NULL_HANDLE, 2, infos, NULL, out)
          == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(!out[0] && out[1]);
   free((void *)(uintptr_t)out[1]);
   return 0;
}
