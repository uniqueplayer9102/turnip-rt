/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "radish/rd_subgroup.h"

int main(void)
{
   const VkPipelineShaderStageCreateFlags varying =
      VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
   const VkPipelineShaderStageCreateFlags full =
      VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
   VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
      .requiredSubgroupSize = RD_SUBGROUP_SIZE,
   };
   VkBaseInStructure unrelated = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                  .pNext = (const VkBaseInStructure *)&required };
   VkPipelineShaderStageCreateInfo stage = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
   };
   assert(rd_subgroup_stage_valid(&stage, false, false));
   stage.flags = varying;
   assert(!rd_subgroup_stage_valid(&stage, false, true));
   assert(rd_subgroup_stage_valid(&stage, true, false));
   stage.flags = full;
   assert(!rd_subgroup_stage_valid(&stage, true, false));
   assert(rd_subgroup_stage_valid(&stage, false, true));
   stage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
   assert(!rd_subgroup_stage_valid(&stage, true, true));
   stage.flags = varying;
   assert(rd_subgroup_stage_valid(&stage, true, true));
   stage.flags = 0;
   stage.pNext = &unrelated;
   assert(!rd_subgroup_stage_valid(&stage, true, true));
   stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
   assert(!rd_subgroup_stage_valid(&stage, false, true));
   assert(rd_subgroup_stage_valid(&stage, true, false));
   for (unsigned size = 0; size <= 128; size++) {
      required.requiredSubgroupSize = size;
      assert(rd_subgroup_stage_valid(&stage, true, true) == (size == 16));
   }
   required.requiredSubgroupSize = 16;
   stage.flags = varying;
   assert(!rd_subgroup_stage_valid(&stage, true, true));
   stage.flags = full;
   assert(rd_subgroup_stage_valid(&stage, true, true));
   stage.flags = 0x80000000u;
   assert(!rd_subgroup_stage_valid(&stage, true, true));

   for (unsigned x = 0; x <= 257; x++) {
      uint32_t size[3] = {x, 1, 1};
      assert(rd_subgroup_workgroup_valid(0, size, 256) == (x > 0 && x <= 256));
      assert(rd_subgroup_workgroup_valid(full, size, 256) ==
             (x > 0 && x <= 256 && x % 16 == 0));
      assert(rd_subgroup_workgroup_valid(full | varying, size, 256) ==
             rd_subgroup_workgroup_valid(full, size, 256));
   }
   const uint32_t multidim[3] = {16, 2, 8};
   const uint32_t bad_x[3] = {8, 2, 1};
   const uint32_t overflow[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
   const uint32_t too_large[3] = {16, 4, 8};
   const uint32_t zero_y[3] = {16, 0, 1};
   assert(rd_subgroup_workgroup_valid(full, multidim, 256));
   assert(!rd_subgroup_workgroup_valid(full, bad_x, 256));
   assert(!rd_subgroup_workgroup_valid(0, overflow, 256));
   assert(!rd_subgroup_workgroup_valid(full, too_large, 256));
   assert(!rd_subgroup_workgroup_valid(0, zero_y, 256));
   const uint32_t depth64[3] = {1, 1, 64}, depth65[3] = {1, 1, 65};
   assert(rd_subgroup_workgroup_valid(0, depth64, 256));
   assert(!rd_subgroup_workgroup_valid(0, depth65, 256));
   puts("radish subgroup stage/workgroup tests passed");
   return 0;
}
