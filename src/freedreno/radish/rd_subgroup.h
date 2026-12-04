/* SPDX-License-Identifier: MIT */
#ifndef RD_SUBGROUP_H
#define RD_SUBGROUP_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

/* API size, not the hardware thread size selected by RADISH_WAVESIZE. */
#define RD_SUBGROUP_SIZE 16
#define RD_MAX_WORKGROUP_DEPTH 64

static inline bool
rd_subgroup_stage_valid(const VkPipelineShaderStageCreateInfo *stage,
                        bool size_control, bool full_subgroups)
{
   const VkPipelineShaderStageCreateFlags varying =
      VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
   const VkPipelineShaderStageCreateFlags full =
      VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
   if ((stage->flags & ~(varying | full)) ||
       ((stage->flags & varying) && !size_control) ||
       ((stage->flags & full) &&
        (!full_subgroups || stage->stage != VK_SHADER_STAGE_COMPUTE_BIT)))
      return false;

   for (const VkBaseInStructure *next = (const VkBaseInStructure *)stage->pNext;
        next; next = next->pNext) {
      if (next->sType != VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO)
         continue;
      const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *required =
         (const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)next;
      /* VUIDs 02754/02755: only compute supports an explicit size, and it
       * cannot be combined with ALLOW_VARYING_SUBGROUP_SIZE. */
      if (!size_control || stage->stage != VK_SHADER_STAGE_COMPUTE_BIT ||
          (stage->flags & varying) || required->requiredSubgroupSize != RD_SUBGROUP_SIZE)
         return false;
   }
   return true;
}

static inline bool
rd_subgroup_workgroup_valid(VkPipelineShaderStageCreateFlags flags,
                            const uint32_t size[3], uint32_t max_invocations)
{
   /* Check each dimension before multiplication to avoid overflow on
    * untrusted cache metadata. The fixed-size subgroup limit is equivalent
    * to max_invocations (VUID 02756). */
   uint64_t count = 1;
   for (unsigned i = 0; i < 3; i++) {
      if (!size[i] || size[i] > max_invocations ||
          (i == 2 && size[i] > RD_MAX_WORKGROUP_DEPTH))
         return false;
      count *= size[i];
      if (count > max_invocations)
         return false;
   }
   /* VUIDs 02757/02758/02759 all reduce to this for min=max=16. */
   return !(flags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) ||
          size[0] % RD_SUBGROUP_SIZE == 0;
}

#endif
