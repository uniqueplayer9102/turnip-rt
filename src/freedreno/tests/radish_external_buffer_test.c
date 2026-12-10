/* SPDX-License-Identifier: MIT */
/* Exercise the driver's external-buffer capability query without a GPU. */
#include <assert.h>
#include <vulkan/vulkan_core.h>
#include "external_buffer_under_test.h"

int main(void)
{
   VkPhysicalDeviceExternalBufferInfo info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
   };
   VkExternalBufferProperties properties = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES,
   };
   const VkExternalMemoryHandleTypeFlags both = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   const VkExternalMemoryFeatureFlags features = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                                                   VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
   rd_GetPhysicalDeviceExternalBufferProperties(NULL, &info, &properties);
   assert(properties.externalMemoryProperties.externalMemoryFeatures == features);
   assert(properties.externalMemoryProperties.compatibleHandleTypes == both);
   assert(properties.externalMemoryProperties.exportFromImportedHandleTypes == both);
   info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   rd_GetPhysicalDeviceExternalBufferProperties(NULL, &info, &properties);
   assert(properties.externalMemoryProperties.externalMemoryFeatures == features);
   info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
   rd_GetPhysicalDeviceExternalBufferProperties(NULL, &info, &properties);
   assert(!properties.externalMemoryProperties.externalMemoryFeatures);
   assert(!properties.externalMemoryProperties.compatibleHandleTypes);
   assert(!properties.externalMemoryProperties.exportFromImportedHandleTypes);
   info.flags = VK_BUFFER_CREATE_PROTECTED_BIT;
   rd_GetPhysicalDeviceExternalBufferProperties(NULL, &info, &properties);
   assert(!properties.externalMemoryProperties.externalMemoryFeatures);
   info.flags = 0;
   info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
   rd_GetPhysicalDeviceExternalBufferProperties(NULL, &info, &properties);
   assert(!properties.externalMemoryProperties.externalMemoryFeatures);
   assert(!properties.externalMemoryProperties.compatibleHandleTypes);
   return 0;
}
