/* SPDX-License-Identifier: MIT */
#ifndef RD_DEPENDENCY_H
#define RD_DEPENDENCY_H

#include <stdbool.h>
#include <vulkan/vulkan_core.h>

static inline bool
rd_dependency_info_valid(const VkDependencyInfo *info)
{
   return info &&
      (!info->memoryBarrierCount || info->pMemoryBarriers) &&
      (!info->bufferMemoryBarrierCount || info->pBufferMemoryBarriers) &&
      (!info->imageMemoryBarrierCount || info->pImageMemoryBarriers);
}

static inline bool
rd_dependency_has_effect(const VkDependencyInfo *info)
{
   if (!rd_dependency_info_valid(info))
      return false;

   for (uint32_t i = 0; i < info->memoryBarrierCount; i++) {
      const VkMemoryBarrier2 *bar = &info->pMemoryBarriers[i];
      if (bar->srcStageMask || bar->dstStageMask || bar->srcAccessMask || bar->dstAccessMask)
         return true;
   }
   for (uint32_t i = 0; i < info->bufferMemoryBarrierCount; i++) {
      const VkBufferMemoryBarrier2 *bar = &info->pBufferMemoryBarriers[i];
      if (bar->srcStageMask || bar->dstStageMask || bar->srcAccessMask || bar->dstAccessMask ||
          bar->srcQueueFamilyIndex != bar->dstQueueFamilyIndex)
         return true;
   }
   for (uint32_t i = 0; i < info->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *bar = &info->pImageMemoryBarriers[i];
      /* Zero scopes do not make a layout/ownership transition a no-op. */
      if (bar->srcStageMask || bar->dstStageMask || bar->srcAccessMask || bar->dstAccessMask ||
          bar->oldLayout != bar->newLayout || bar->srcQueueFamilyIndex != bar->dstQueueFamilyIndex)
         return true;
   }
   return false;
}

#endif
