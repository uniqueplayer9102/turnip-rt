/* Exercise generated KHR alias/proc gating without a physical device. */
#include <assert.h>
#include "vk_dispatch_table.h"
#include "vk_extensions.h"

static VKAPI_ATTR VkResult VKAPI_CALL
map(VkDevice device, const VkMemoryMapInfo *info, void **data)
{
   return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
unmap(VkDevice device, const VkMemoryUnmapInfo *info)
{
   return VK_SUCCESS;
}

int main(void)
{
   /* Radish implements the unsuffixed bodies. The generator installs aliases. */
   const struct vk_device_entrypoint_table entrypoints = {
      .MapMemory2 = map,
      .UnmapMemory2 = unmap,
   };
   struct vk_device_dispatch_table dispatch;
   vk_device_dispatch_table_from_entrypoints(&dispatch, &entrypoints, true);
   struct vk_instance_extension_table instance = {0};
   struct vk_device_extension_table device = {0};
   const char *names[] = {"vkMapMemory2KHR", "vkUnmapMemory2KHR"};
   PFN_vkVoidFunction expected[] = {(PFN_vkVoidFunction)map, (PFN_vkVoidFunction)unmap};
   for (unsigned i = 0; i < 2; i++) {
      assert(!vk_device_dispatch_table_get_if_supported(&dispatch, names[i],
                VK_API_VERSION_1_1, &instance, &device));
      device.KHR_map_memory2 = true;
      assert(vk_device_dispatch_table_get_if_supported(&dispatch, names[i],
                VK_API_VERSION_1_1, &instance, &device) == expected[i]);
      device.KHR_map_memory2 = false;
   }
   device.KHR_map_memory2 = true;
   assert(!vk_device_dispatch_table_get_if_supported(&dispatch, "vkMapMemory2",
             VK_API_VERSION_1_1, &instance, &device));
   assert(!vk_device_dispatch_table_get_if_supported(&dispatch, "vkUnmapMemory2",
             VK_API_VERSION_1_1, &instance, &device));
   return 0;
}
