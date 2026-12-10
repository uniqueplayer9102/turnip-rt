/* SPDX-License-Identifier: MIT
 * Actual ICD/loader behavior only; host mode never enumerates physical devices.
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define REQUIRE(condition) do { if (!(condition)) { \
   fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); \
} } while (0)
#define CHECK(call) do { VkResult result_ = (call); if (result_ != VK_SUCCESS) { \
   fprintf(stderr, "%s: VkResult %d\n", #call, result_); exit(1); \
} } while (0)
#define GLOBAL_FUNCTIONS(X) \
   X(EnumerateInstanceVersion) X(EnumerateInstanceExtensionProperties) X(CreateInstance)
#define INSTANCE_FUNCTIONS(X) \
   X(DestroyInstance) X(CreateDebugUtilsMessengerEXT) X(DestroyDebugUtilsMessengerEXT) \
   X(SubmitDebugUtilsMessageEXT)
#define PHYSICAL_FUNCTIONS(X) \
   X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) \
   X(GetPhysicalDeviceFeatures2) X(EnumerateDeviceExtensionProperties) \
   X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
   X(GetPhysicalDeviceExternalBufferProperties) \
   X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_FUNCTIONS(X) \
   X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) \
   X(CreatePrivateDataSlotEXT) X(DestroyPrivateDataSlotEXT) X(SetPrivateDataEXT) X(GetPrivateDataEXT) \
   X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
   X(MapMemory) X(UnmapMemory) X(MapMemory2KHR) X(UnmapMemory2KHR) X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
   X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
   X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
   X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) \
   X(CreatePipelineCache) X(GetPipelineCacheData) X(DestroyPipelineCache) \
   X(CreateComputePipelines) X(DestroyPipeline) X(CreateCommandPool) X(DestroyCommandPool) \
   X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) \
   X(CmdPipelineBarrier) X(CmdPushConstants) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) \
   X(CreateFence) X(DestroyFence) X(ResetFences) X(QueueSubmit) X(WaitForFences)
#define DECLARE(name) static PFN_vk##name vk##name;
GLOBAL_FUNCTIONS(DECLARE)
INSTANCE_FUNCTIONS(DECLARE)
PHYSICAL_FUNCTIONS(DECLARE)
DEVICE_FUNCTIONS(DECLARE)
#undef DECLARE
static PFN_vkGetInstanceProcAddr get_instance_proc;

static bool
has_extension(const VkExtensionProperties *extensions, uint32_t count, const char *name)
{
   for (uint32_t i = 0; i < count; i++)
      if (!strcmp(extensions[i].extensionName, name))
         return true;
   return false;
}

static VkExtensionProperties *
extensions_for(VkPhysicalDevice physical, uint32_t *count)
{
   if (physical)
      CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, count, NULL));
   else
      CHECK(vkEnumerateInstanceExtensionProperties(NULL, count, NULL));
   REQUIRE(*count > 0);
   VkExtensionProperties *extensions = calloc(*count, sizeof(*extensions));
   REQUIRE(extensions);
   if (physical)
      CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, count, extensions));
   else
      CHECK(vkEnumerateInstanceExtensionProperties(NULL, count, extensions));
   for (uint32_t i = 0; i < *count; i++) {
      REQUIRE(extensions[i].specVersion > 0);
      printf("%s_EXTENSION %s version=%u\n", physical ? "DEVICE" : "INSTANCE",
             extensions[i].extensionName, extensions[i].specVersion);
   }
   return extensions;
}

struct messages {
   unsigned calls;
   bool saw_missing, saw_payload;
};
static const char missing_extension[] = "VK_RADISH_enablement_missing_extension";
static const char payload[] = "Radish enablement callback payload";

static VKAPI_ATTR VkBool32 VKAPI_CALL
message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT type,
        const VkDebugUtilsMessengerCallbackDataEXT *data, void *user)
{
   (void)severity;
   (void)type;
   struct messages *state = user;
   state->calls++;
   if (data->pMessage && strstr(data->pMessage, missing_extension))
      state->saw_missing = true;
   if (data->pMessage && !strcmp(data->pMessage, payload) &&
       data->pMessageIdName && !strcmp(data->pMessageIdName, "radish-enablement") &&
       data->messageIdNumber == 506)
      state->saw_payload = true;
   return VK_FALSE;
}

static VkInstance
instance_behavior(bool direct)
{
   uint32_t version = 0;
   CHECK(vkEnumerateInstanceVersion(&version));
   REQUIRE(direct ? version == VK_API_VERSION_1_1 : version >= VK_API_VERSION_1_1);
   uint32_t count = 0;
   VkExtensionProperties *extensions = extensions_for(VK_NULL_HANDLE, &count);
   REQUIRE(has_extension(extensions, count, VK_EXT_DEBUG_UTILS_EXTENSION_NAME));
   REQUIRE(!has_extension(extensions, count, missing_extension));
   REQUIRE(!has_extension(extensions, count, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME));
   REQUIRE(!has_extension(extensions, count, VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME));
   REQUIRE(!has_extension(extensions, count, VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME));
   free(extensions);

   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "radish-enablement-behavior", .apiVersion = VK_API_VERSION_1_1,
   };
   struct messages initialization = {0};
   VkDebugUtilsMessengerCreateInfoEXT debug = {
      .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
      .pfnUserCallback = message, .pUserData = &initialization,
   };
   const char *names[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, missing_extension};
   VkInstanceCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &debug,
      .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = names,
   };
   VkInstance instance = VK_NULL_HANDLE;
   VkResult result = vkCreateInstance(&info, NULL, &instance);
   REQUIRE(result == VK_ERROR_EXTENSION_NOT_PRESENT);
   /* The direct ICD, not loader diagnostics, must identify the rejected name. */
   if (direct)
      REQUIRE(initialization.calls > 0 && initialization.saw_missing);
   initialization = (struct messages){0};
   info.enabledExtensionCount = 1;
   info.pNext = NULL;
   CHECK(vkCreateInstance(&info, NULL, &instance));
#define LOAD_INSTANCE(name) do { \
   vk##name = (PFN_vk##name)get_instance_proc(instance, "vk" #name); REQUIRE(vk##name); \
} while (0);
   INSTANCE_FUNCTIONS(LOAD_INSTANCE)
#undef LOAD_INSTANCE

   struct messages general = {0}, validation = {0};
   debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT;
   debug.pUserData = &general;
   VkDebugUtilsMessengerEXT first, second;
   CHECK(vkCreateDebugUtilsMessengerEXT(instance, &debug, NULL, &first));
   debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
   debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
   debug.pUserData = &validation;
   CHECK(vkCreateDebugUtilsMessengerEXT(instance, &debug, NULL, &second));
   VkDebugUtilsMessengerCallbackDataEXT data = {
      .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT,
      .pMessageIdName = "radish-enablement", .messageIdNumber = 506, .pMessage = payload,
   };
   vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                               VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &data);
   REQUIRE(general.calls == 1 && general.saw_payload && validation.calls == 0);
   vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                               VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, &data);
   vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                               VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &data);
   REQUIRE(general.calls == 1 && validation.calls == 0);
   vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                               VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, &data);
   REQUIRE(validation.calls == 1 && validation.saw_payload);
   vkDestroyDebugUtilsMessengerEXT(instance, first, NULL);
   vkSubmitDebugUtilsMessageEXT(instance, VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                               VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &data);
   REQUIRE(general.calls == 1 && validation.calls == 1);
   vkDestroyDebugUtilsMessengerEXT(instance, second, NULL);
   REQUIRE(initialization.calls == 0);
   printf("RADISH_ENABLEMENT_%s_INSTANCE PASS api=1.1 extensions=%u callbacks=filtered rejected_extension=accurate\n",
          direct ? "HOST" : "DEVICE", count);
   return instance;
}
#define MAX_INVOCATIONS 256u
#define STRIDE 8u
#define BUFFER_SIZE (MAX_INVOCATIONS * STRIDE * sizeof(uint32_t))
#define SENTINEL 0xcdcdcdcdu

struct gpu {
   VkDevice device;
   VkQueue queue;
   VkBuffer buffer;
   VkDeviceMemory memory;
   VkDescriptorSetLayout set_layout;
   VkDescriptorPool descriptor_pool;
   VkDescriptorSet set;
   VkPipelineLayout layout;
   VkCommandPool command_pool;
   VkCommandBuffer command;
   VkFence fence;
   uint32_t *mapped;
   bool coherent;
};

static VkPhysicalDevice
select_device(VkInstance instance, VkPhysicalDeviceProperties *properties)
{
#define LOAD_PHYSICAL(name) do { \
   vk##name = (PFN_vk##name)get_instance_proc(instance, "vk" #name); REQUIRE(vk##name); \
} while (0);
   PHYSICAL_FUNCTIONS(LOAD_PHYSICAL)
#undef LOAD_PHYSICAL
   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   REQUIRE(count > 0);
   VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
   REQUIRE(devices);
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   VkPhysicalDevice selected = VK_NULL_HANDLE;
   for (uint32_t i = 0; i < count; i++) {
      VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      vkGetPhysicalDeviceProperties2(devices[i], &props);
      /* Refuse any other loader-selected ICD, even if it implements these features. */
      REQUIRE(!strncmp(props.properties.deviceName, "Radish ", 7));
      REQUIRE(props.properties.vendorID == 0x5143 && props.properties.deviceID == 506);
      REQUIRE(selected == VK_NULL_HANDLE);
      selected = devices[i];
      *properties = props.properties;
   }
   free(devices);
   REQUIRE(selected);
   return selected;
}

static uint32_t
capabilities(VkPhysicalDevice physical, VkPhysicalDeviceProperties *properties)
{
   uint32_t count = 0;
   VkExtensionProperties *extensions = extensions_for(physical, &count);
   const char *required[] = {
      VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME,
      VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME, VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME,
      VK_EXT_PRIVATE_DATA_EXTENSION_NAME, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME,
   };
   for (unsigned i = 0; i < sizeof(required) / sizeof(required[0]); i++)
      REQUIRE(has_extension(extensions, count, required[i]));
   const char *absent[] = {
      VK_EXT_DEBUG_UTILS_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME,
      VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
      VK_KHR_SHADER_SUBGROUP_EXTENDED_TYPES_EXTENSION_NAME,
   };
   for (unsigned i = 0; i < sizeof(absent) / sizeof(absent[0]); i++)
      REQUIRE(!has_extension(extensions, count, absent[i]));
   free(extensions);

   VkPhysicalDeviceMemoryPriorityFeaturesEXT memory_priority = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT,
   };
   VkPhysicalDevicePrivateDataFeaturesEXT private_data = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES_EXT, .pNext = &memory_priority,
   };
   VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT, .pNext = &private_data,
   };
   VkPhysicalDeviceShaderFloat16Int8Features arithmetic = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, .pNext = &placed,
   };
   VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures extended = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES, .pNext = &arithmetic,
   };
   VkPhysicalDeviceBufferDeviceAddressFeatures addresses = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .pNext = &extended,
   };
   VkPhysicalDeviceShaderExpectAssumeFeaturesKHR expect = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES_KHR, .pNext = &addresses,
   };
   VkPhysicalDeviceSubgroupSizeControlFeaturesEXT subgroup = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT, .pNext = &expect,
   };
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &subgroup,
   };
   vkGetPhysicalDeviceFeatures2(physical, &features);
   REQUIRE(subgroup.subgroupSizeControl && subgroup.computeFullSubgroups && expect.shaderExpectAssume);
   REQUIRE(private_data.privateData && memory_priority.memoryPriority);
   REQUIRE(!placed.memoryMapPlaced && !placed.memoryMapRangePlaced && !placed.memoryUnmapReserve);
   REQUIRE(!addresses.bufferDeviceAddress && !addresses.bufferDeviceAddressCaptureReplay &&
           !addresses.bufferDeviceAddressMultiDevice);
   REQUIRE(!extended.shaderSubgroupExtendedTypes && !arithmetic.shaderFloat16);
   REQUIRE(!features.features.shaderInt16 && !features.features.shaderInt64);

   VkPhysicalDeviceSubgroupSizeControlPropertiesEXT size = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT,
   };
   VkPhysicalDeviceSubgroupProperties basic = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &size,
   };
   VkPhysicalDeviceProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &basic,
   };
   vkGetPhysicalDeviceProperties2(physical, &props);
   *properties = props.properties;
   REQUIRE(properties->apiVersion == VK_API_VERSION_1_1);
   REQUIRE(basic.subgroupSize == 16 && size.minSubgroupSize == 16 && size.maxSubgroupSize == 16);
   REQUIRE(size.requiredSubgroupSizeStages == VK_SHADER_STAGE_COMPUTE_BIT);
   REQUIRE(basic.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
   REQUIRE(basic.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT);
   REQUIRE(size.maxComputeWorkgroupSubgroups == properties->limits.maxComputeWorkGroupInvocations / 16);
   VkPhysicalDeviceExternalBufferInfo external = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
   };
   VkExternalBufferProperties external_properties = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES,
   };
   vkGetPhysicalDeviceExternalBufferProperties(physical, &external, &external_properties);
   REQUIRE(external_properties.externalMemoryProperties.externalMemoryFeatures &
           VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
   external.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
   vkGetPhysicalDeviceExternalBufferProperties(physical, &external, &external_properties);
   REQUIRE(!external_properties.externalMemoryProperties.externalMemoryFeatures &&
           !external_properties.externalMemoryProperties.compatibleHandleTypes);
   REQUIRE(properties->limits.maxComputeWorkGroupInvocations >= 64);
   REQUIRE(properties->limits.maxComputeWorkGroupSize[0] >= 32 &&
           properties->limits.maxComputeWorkGroupSize[1] >= 2);
   printf("RADISH_ENABLEMENT_DEVICE name=%s api=1.1 subgroup=%u min=%u max=%u max_subgroups=%u features=verified\n",
          properties->deviceName, basic.subgroupSize, size.minSubgroupSize,
          size.maxSubgroupSize, size.maxComputeWorkgroupSubgroups);
   return basic.subgroupSize;
}

static void
create_gpu(struct gpu *gpu, VkPhysicalDevice physical)
{
   uint32_t family_count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, NULL);
   REQUIRE(family_count);
   VkQueueFamilyProperties *families = calloc(family_count, sizeof(*families));
   REQUIRE(families);
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
   uint32_t family = UINT32_MAX;
   for (uint32_t i = 0; i < family_count; i++)
      if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && families[i].queueCount) {
         family = i;
         break;
      }
   free(families);
   REQUIRE(family != UINT32_MAX);
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
   };
   VkPhysicalDeviceFeatures unsupported = {.shaderInt64 = VK_TRUE};
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue, .pEnabledFeatures = &unsupported,
   };
   VkDevice rejected = VK_NULL_HANDLE;
   REQUIRE(vkCreateDevice(physical, &device_info, NULL, &rejected) == VK_ERROR_FEATURE_NOT_PRESENT);
   VkPhysicalDeviceMemoryPriorityFeaturesEXT memory_priority = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT, .memoryPriority = VK_TRUE,
   };
   VkPhysicalDevicePrivateDataFeaturesEXT private_data = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES_EXT,
      .pNext = &memory_priority, .privateData = VK_TRUE,
   };
   VkPhysicalDeviceShaderExpectAssumeFeaturesKHR expect = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES_KHR,
      .pNext = &private_data, .shaderExpectAssume = VK_TRUE,
   };
   VkPhysicalDeviceSubgroupSizeControlFeaturesEXT subgroup = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT,
      .pNext = &expect, .subgroupSizeControl = VK_TRUE, .computeFullSubgroups = VK_TRUE,
   };
   const char *names[] = {
      VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME,
      VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME, VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME,
      VK_EXT_PRIVATE_DATA_EXTENSION_NAME, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME,
   };
   device_info.pEnabledFeatures = NULL;
   device_info.pNext = &subgroup;
   device_info.enabledExtensionCount = sizeof(names) / sizeof(names[0]);
   device_info.ppEnabledExtensionNames = names;
   CHECK(vkCreateDevice(physical, &device_info, NULL, &gpu->device));
#define LOAD_DEVICE(name) do { \
   vk##name = (PFN_vk##name)vkGetDeviceProcAddr(gpu->device, "vk" #name); REQUIRE(vk##name); \
} while (0);
   DEVICE_FUNCTIONS(LOAD_DEVICE)
#undef LOAD_DEVICE
   vkGetDeviceQueue(gpu->device, family, 0, &gpu->queue);
   /* The two enum fields below are ignored in this configuration. Exercise
    * the actual loader/ICD path, including Mesa's sampler state initialization. */
   VkSamplerCreateInfo sampler_info = {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
      .compareEnable = VK_FALSE, .compareOp = VK_COMPARE_OP_MAX_ENUM,
      .borderColor = VK_BORDER_COLOR_MAX_ENUM,
   };
   VkSampler sampler;
   CHECK(vkCreateSampler(gpu->device, &sampler_info, NULL, &sampler));
   vkDestroySampler(gpu->device, sampler, NULL);
   VkBufferCreateInfo buffer = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BUFFER_SIZE,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CHECK(vkCreateBuffer(gpu->device, &buffer, NULL, &gpu->buffer));
   VkPrivateDataSlotCreateInfoEXT slot_info = {
      .sType = VK_STRUCTURE_TYPE_PRIVATE_DATA_SLOT_CREATE_INFO_EXT,
   };
   VkPrivateDataSlotEXT slots[2];
   CHECK(vkCreatePrivateDataSlotEXT(gpu->device, &slot_info, NULL, &slots[0]));
   CHECK(vkCreatePrivateDataSlotEXT(gpu->device, &slot_info, NULL, &slots[1]));
   uint64_t data = UINT64_MAX;
   vkGetPrivateDataEXT(gpu->device, VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)gpu->buffer, slots[0], &data);
   REQUIRE(data == 0);
   CHECK(vkSetPrivateDataEXT(gpu->device, VK_OBJECT_TYPE_BUFFER,
                             (uint64_t)(uintptr_t)gpu->buffer, slots[0], UINT64_C(0x123456789abcdef0)));
   vkGetPrivateDataEXT(gpu->device, VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)gpu->buffer, slots[1], &data);
   REQUIRE(data == 0);
   vkGetPrivateDataEXT(gpu->device, VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)gpu->buffer, slots[0], &data);
   REQUIRE(data == UINT64_C(0x123456789abcdef0));
   vkDestroyPrivateDataSlotEXT(gpu->device, slots[0], NULL);
   vkDestroyPrivateDataSlotEXT(gpu->device, slots[1], NULL);
   puts("RADISH_ENABLEMENT_PRIVATE_DATA PASS slots=2");
   VkMemoryRequirements requirements;
   vkGetBufferMemoryRequirements(gpu->device, gpu->buffer, &requirements);
   VkPhysicalDeviceMemoryProperties memory_properties;
   vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
   uint32_t memory_type = UINT32_MAX;
   for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
      if ((requirements.memoryTypeBits & (1u << i)) &&
          (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
         memory_type = i;
         gpu->coherent = memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
         break;
      }
   REQUIRE(memory_type != UINT32_MAX);
   VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = requirements.size, .memoryTypeIndex = memory_type,
   };
   VkMemoryPriorityAllocateInfoEXT allocation_priority = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
   };
   allocation.pNext = &allocation_priority;
   const float priorities[] = {0.0f, 0.5f, 1.0f};
   for (unsigned i = 0; i < sizeof(priorities) / sizeof(priorities[0]); i++) {
      allocation_priority.priority = priorities[i];
      VkDeviceMemory test_memory;
      CHECK(vkAllocateMemory(gpu->device, &allocation, NULL, &test_memory));
      vkFreeMemory(gpu->device, test_memory, NULL);
   }
   allocation_priority.priority = 0.5f;
   CHECK(vkAllocateMemory(gpu->device, &allocation, NULL, &gpu->memory));
   CHECK(vkBindBufferMemory(gpu->device, gpu->buffer, gpu->memory, 0));
   VkMemoryMapInfoKHR map = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR,
      .memory = gpu->memory, .size = VK_WHOLE_SIZE,
   };
   CHECK(vkMapMemory2KHR(gpu->device, &map, (void **)&gpu->mapped));
   for (unsigned i = 0; i < MAX_INVOCATIONS * STRIDE; i++)
      gpu->mapped[i] = 0x12345678u ^ (i * 0x9e3779b9u);
   VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gpu->memory, .size = VK_WHOLE_SIZE,
   };
   if (!gpu->coherent)
      CHECK(vkFlushMappedMemoryRanges(gpu->device, 1, &range));
   VkMemoryUnmapInfoKHR unmap = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = gpu->memory};
   CHECK(vkUnmapMemory2KHR(gpu->device, &unmap));
   gpu->mapped = NULL;
   /* Vulkan permits byte offsets; the returned pointer minus the offset is
    * aligned, rather than the offset itself. Check the real ICD on device. */
   map.offset = 1;
   void *unaligned_map = NULL;
   CHECK(vkMapMemory2KHR(gpu->device, &map, &unaligned_map));
   VkPhysicalDeviceProperties properties;
   vkGetPhysicalDeviceProperties(physical, &properties);
   REQUIRE(((uintptr_t)unaligned_map - map.offset) % properties.limits.minMemoryMapAlignment == 0);
   CHECK(vkUnmapMemory2KHR(gpu->device, &unmap));
   void *legacy_map = NULL;
   CHECK(vkMapMemory(gpu->device, gpu->memory, 1, VK_WHOLE_SIZE, 0, &legacy_map));
   REQUIRE(((uintptr_t)legacy_map - 1) % properties.limits.minMemoryMapAlignment == 0);
   vkUnmapMemory(gpu->device, gpu->memory);
   map.offset = 0;
   CHECK(vkMapMemory2KHR(gpu->device, &map, (void **)&gpu->mapped));
   if (!gpu->coherent)
      CHECK(vkInvalidateMappedMemoryRanges(gpu->device, 1, &range));
   for (unsigned i = 0; i < MAX_INVOCATIONS * STRIDE; i++)
      REQUIRE(gpu->mapped[i] == (0x12345678u ^ (i * 0x9e3779b9u)));
   puts("RADISH_ENABLEMENT_MAP_MEMORY2 PASS sentinel_roundtrip=2048_words");

   VkDescriptorSetLayoutBinding binding = {
      .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
   };
   VkDescriptorSetLayoutCreateInfo set_layout = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding,
   };
   CHECK(vkCreateDescriptorSetLayout(gpu->device, &set_layout, NULL, &gpu->set_layout));
   VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   VkDescriptorPoolCreateInfo descriptor_pool = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size,
   };
   CHECK(vkCreateDescriptorPool(gpu->device, &descriptor_pool, NULL, &gpu->descriptor_pool));
   VkDescriptorSetAllocateInfo set = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = gpu->descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &gpu->set_layout,
   };
   CHECK(vkAllocateDescriptorSets(gpu->device, &set, &gpu->set));
   VkDescriptorBufferInfo buffer_info = {gpu->buffer, 0, BUFFER_SIZE};
   VkWriteDescriptorSet write = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = gpu->set,
      .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &buffer_info,
   };
   vkUpdateDescriptorSets(gpu->device, 1, &write, 0, NULL);
   VkPipelineLayoutCreateInfo layout = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &gpu->set_layout,
   };
   CHECK(vkCreatePipelineLayout(gpu->device, &layout, NULL, &gpu->layout));
   VkCommandPoolCreateInfo command_pool = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family,
   };
   CHECK(vkCreateCommandPool(gpu->device, &command_pool, NULL, &gpu->command_pool));
   VkCommandBufferAllocateInfo command = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = gpu->command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
   };
   CHECK(vkAllocateCommandBuffers(gpu->device, &command, &gpu->command));
   /* Common stage masks may include stages unavailable on this device. */
   const VkShaderStageFlags masks[] = {VK_SHADER_STAGE_ALL_GRAPHICS, VK_SHADER_STAGE_ALL};
   for (unsigned i = 0; i < sizeof(masks) / sizeof(masks[0]); i++) {
      VkPushConstantRange push_range = {.stageFlags = masks[i], .offset = 0, .size = 4};
      VkPipelineLayoutCreateInfo push_layout_info = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
         .pushConstantRangeCount = 1, .pPushConstantRanges = &push_range,
      };
      VkPipelineLayout push_layout;
      CHECK(vkCreatePipelineLayout(gpu->device, &push_layout_info, NULL, &push_layout));
      VkCommandBufferBeginInfo push_begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      CHECK(vkBeginCommandBuffer(gpu->command, &push_begin));
      uint32_t value = 0x12345678;
      vkCmdPushConstants(gpu->command, push_layout, masks[i], 0, sizeof(value), &value);
      CHECK(vkEndCommandBuffer(gpu->command));
      CHECK(vkResetCommandBuffer(gpu->command, 0));
      vkDestroyPipelineLayout(gpu->device, push_layout, NULL);
   }
   VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(vkCreateFence(gpu->device, &fence, NULL, &gpu->fence));
}

static VkShaderModule
load_shader(VkDevice device, const char *directory, const char *name, bool expect)
{
   char path[4096];
   int written = snprintf(path, sizeof(path), "%s/%s.spv", directory, name);
   REQUIRE(written > 0 && (size_t)written < sizeof(path));
   FILE *file = fopen(path, "rb");
   REQUIRE(file);
   REQUIRE(fseek(file, 0, SEEK_END) == 0);
   long length = ftell(file);
   REQUIRE(length >= 20 && length % 4 == 0);
   rewind(file);
   uint32_t *words = malloc((size_t)length);
   REQUIRE(words && fread(words, 1, (size_t)length, file) == (size_t)length);
   REQUIRE(fclose(file) == 0);
   REQUIRE(words[0] == 0x07230203 && words[1] <= 0x00010300);
   /* Refuse precompiled shaders that optimized away the semantics under test. */
   bool saw_assume = false, saw_expect = false, saw_nonsemantic = false, saw_nonsemantic_use = false;
   uint32_t nonsemantic_id = 0;
   size_t word_count = (size_t)length / sizeof(uint32_t);
   for (size_t offset = 5; offset < word_count;) {
      uint32_t size = words[offset] >> 16, opcode = words[offset] & 0xffff;
      REQUIRE(size > 0 && size <= word_count - offset);
      saw_assume |= opcode == 5630;
      saw_expect |= opcode == 5631;
      if (opcode == 11 && size >= 3) {
         const char *text = (const char *)&words[offset + 2];
         size_t text_size = (size - 2) * sizeof(uint32_t);
         REQUIRE(memchr(text, 0, text_size));
         if (text_size >= 13 && !strncmp(text, "NonSemantic.", 12)) {
            saw_nonsemantic = true;
            nonsemantic_id = words[offset + 1];
         }
      }
      if (opcode == 12 && size >= 5 && nonsemantic_id && words[offset + 3] == nonsemantic_id)
         saw_nonsemantic_use = true;
      offset += size;
   }
   if (expect)
      REQUIRE(saw_assume && saw_expect && saw_nonsemantic && saw_nonsemantic_use);
   VkShaderModuleCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)length, .pCode = words,
   };
   VkShaderModule module;
   CHECK(vkCreateShaderModule(device, &info, NULL, &module));
   free(words);
   return module;
}

struct pipeline_case {
   const char *name;
   unsigned shader;
   uint32_t x, y;
   VkPipelineShaderStageCreateFlags flags;
   bool required;
};
static const struct pipeline_case cases[] = {
   {"plain-default-16x2", 0, 16, 2, 0, false},
   {"plain-full-16x2", 0, 16, 2, VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT, false},
   {"plain-required-full-16x2", 0, 16, 2, VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT, true},
   {"subgroup-default-32x1", 1, 32, 1, 0, false},
   {"subgroup-required-32x1", 1, 32, 1, 0, true},
   {"subgroup-required-full-16x2", 1, 16, 2, VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT, true},
   {"subgroup-required-full-32x2", 1, 32, 2, VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT, true},
   {"subgroup-varying-full-32x2", 1, 32, 2,
      VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT_EXT |
      VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT, false},
   {"expect-assume-nonsemantic", 2, 16, 1, 0, false},
};

static void
readback(const struct gpu *gpu, const struct pipeline_case *test, uint32_t subgroup_size)
{
   uint32_t count = test->x * test->y;
   uint32_t expected[MAX_INVOCATIONS * STRIDE];
   uint32_t lanes[MAX_INVOCATIONS] = {0}, active[MAX_INVOCATIONS] = {0}, elected[MAX_INVOCATIONS] = {0};
   for (unsigned i = 0; i < MAX_INVOCATIONS * STRIDE; i++)
      expected[i] = SENTINEL;
   for (unsigned i = 0; i < MAX_INVOCATIONS; i++)
      expected[i * STRIDE] = i + 1;
   for (uint32_t i = 0; i < count; i++) {
      uint32_t base = i * STRIDE;
      if (test->shader == 0) {
         expected[base + 1] = i % test->x;
         expected[base + 2] = i / test->x;
         expected[base + 3] = i;
         expected[base + 4] = (i + 1) * 13 + i;
      } else if (test->shader == 2) {
         expected[base + 1] = (i + 1) * 7 + (((i + 1) & 1) ? 3 : 5);
         expected[base + 2] = (i + 1) & 1;
         expected[base + 3] = i + 1;
      } else {
         const uint32_t *result = gpu->mapped + base;
         REQUIRE(result[1] == subgroup_size && result[2] < subgroup_size);
         uint32_t group = result[3], groups = count / subgroup_size;
         REQUIRE(group < groups && result[4] == groups);
         REQUIRE(result[5] == subgroup_size && result[6] == i && result[7] <= 1);
         REQUIRE(!(lanes[group] & (1u << result[2])));
         lanes[group] |= 1u << result[2];
         active[group]++;
         elected[group] += result[7];
         for (unsigned j = 1; j < STRIDE; j++)
            expected[base + j] = result[j];
      }
   }
   if (test->shader == 1)
      for (uint32_t group = 0; group < count / subgroup_size; group++) {
         REQUIRE(lanes[group] == (1u << subgroup_size) - 1);
         REQUIRE(active[group] == subgroup_size && elected[group] == 1);
      }
   for (unsigned i = 0; i < MAX_INVOCATIONS * STRIDE; i++)
      if (gpu->mapped[i] != expected[i]) {
         fprintf(stderr, "%s word=%u got=%08x expected=%08x\n",
                 test->name, i, gpu->mapped[i], expected[i]);
         exit(1);
      }
}

static void
run_pipeline(struct gpu *gpu, VkPipelineCache cache, VkShaderModule *shaders,
             const struct pipeline_case *test, uint32_t subgroup_size, const char *phase)
{
   uint32_t dimensions[] = {test->x, test->y};
   VkSpecializationMapEntry entries[] = {{0, 0, sizeof(uint32_t)}, {1, sizeof(uint32_t), sizeof(uint32_t)}};
   VkSpecializationInfo specialization = {
      .mapEntryCount = 2, .pMapEntries = entries, .dataSize = sizeof(dimensions), .pData = dimensions,
   };
   VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT required = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
      .requiredSubgroupSize = subgroup_size,
   };
   VkComputePipelineCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = test->required ? &required : NULL, .flags = test->flags,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shaders[test->shader], .pName = "main",
         .pSpecializationInfo = test->shader == 2 ? NULL : &specialization,
      },
      .layout = gpu->layout,
   };
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(gpu->device, cache, 1, &info, NULL, &pipeline));
   for (unsigned i = 0; i < MAX_INVOCATIONS * STRIDE; i++)
      gpu->mapped[i] = SENTINEL;
   for (unsigned i = 0; i < MAX_INVOCATIONS; i++)
      gpu->mapped[i * STRIDE] = i + 1;
   VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = gpu->memory, .size = VK_WHOLE_SIZE,
   };
   if (!gpu->coherent)
      CHECK(vkFlushMappedMemoryRanges(gpu->device, 1, &range));
   CHECK(vkResetCommandBuffer(gpu->command, 0));
   VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   CHECK(vkBeginCommandBuffer(gpu->command, &begin));
   VkMemoryBarrier before = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
   };
   vkCmdPipelineBarrier(gpu->command, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, 1, &before, 0, NULL, 0, NULL);
   vkCmdBindPipeline(gpu->command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   vkCmdBindDescriptorSets(gpu->command, VK_PIPELINE_BIND_POINT_COMPUTE, gpu->layout,
                           0, 1, &gpu->set, 0, NULL);
   vkCmdDispatch(gpu->command, 1, 1, 1);
   VkMemoryBarrier after = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   vkCmdPipelineBarrier(gpu->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                        0, 1, &after, 0, NULL, 0, NULL);
   CHECK(vkEndCommandBuffer(gpu->command));
   CHECK(vkResetFences(gpu->device, 1, &gpu->fence));
   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &gpu->command,
   };
   CHECK(vkQueueSubmit(gpu->queue, 1, &submit, gpu->fence));
   CHECK(vkWaitForFences(gpu->device, 1, &gpu->fence, VK_TRUE, UINT64_C(5000000000)));
   if (!gpu->coherent)
      CHECK(vkInvalidateMappedMemoryRanges(gpu->device, 1, &range));
   readback(gpu, test, subgroup_size);
   vkDestroyPipeline(gpu->device, pipeline, NULL);
   printf("RADISH_ENABLEMENT_READBACK PASS cache=%s case=%s invocations=%u\n",
          phase, test->name, test->x * test->y);
}

static void
cache_behavior(struct gpu *gpu, const char *directory, uint32_t subgroup_size)
{
   VkShaderModule shaders[] = {
      load_shader(gpu->device, directory, "plain", false),
      load_shader(gpu->device, directory, "subgroup", false),
      load_shader(gpu->device, directory, "expect", true),
   };
   VkPipelineCacheCreateInfo cache_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
   VkPipelineCache cache;
   CHECK(vkCreatePipelineCache(gpu->device, &cache_info, NULL, &cache));
   const unsigned count = sizeof(cases) / sizeof(cases[0]);
   for (unsigned i = 0; i < count; i++)
      run_pipeline(gpu, cache, shaders, &cases[i], subgroup_size, "cold");
   size_t size = 0;
   CHECK(vkGetPipelineCacheData(gpu->device, cache, &size, NULL));
   REQUIRE(size > sizeof(VkPipelineCacheHeaderVersionOne));
   void *data = malloc(size);
   REQUIRE(data);
   CHECK(vkGetPipelineCacheData(gpu->device, cache, &size, data));
   VkPipelineCacheHeaderVersionOne header;
   memcpy(&header, data, sizeof(header));
   REQUIRE(header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.headerSize >= sizeof(header) && header.headerSize < size);
   REQUIRE(header.vendorID == 0x5143 && header.deviceID == 506);
   vkDestroyPipelineCache(gpu->device, cache, NULL);
   cache_info.initialDataSize = size;
   cache_info.pInitialData = data;
   CHECK(vkCreatePipelineCache(gpu->device, &cache_info, NULL, &cache));
   free(data);
   for (unsigned i = count; i > 0; i--)
      run_pipeline(gpu, cache, shaders, &cases[i - 1], subgroup_size, "warm-imported");
   vkDestroyPipelineCache(gpu->device, cache, NULL);
   for (unsigned i = 0; i < sizeof(shaders) / sizeof(shaders[0]); i++)
      vkDestroyShaderModule(gpu->device, shaders[i], NULL);
   printf("RADISH_ENABLEMENT_GPU_READBACK PASS dispatches=%u cache_bytes=%zu\n", count * 2, size);
}

static void
destroy_gpu(struct gpu *gpu)
{
   vkDestroyFence(gpu->device, gpu->fence, NULL);
   vkDestroyCommandPool(gpu->device, gpu->command_pool, NULL);
   vkDestroyPipelineLayout(gpu->device, gpu->layout, NULL);
   vkDestroyDescriptorPool(gpu->device, gpu->descriptor_pool, NULL);
   vkDestroyDescriptorSetLayout(gpu->device, gpu->set_layout, NULL);
   VkMemoryUnmapInfoKHR unmap = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = gpu->memory};
   CHECK(vkUnmapMemory2KHR(gpu->device, &unmap));
   vkDestroyBuffer(gpu->device, gpu->buffer, NULL);
   vkFreeMemory(gpu->device, gpu->memory, NULL);
   vkDestroyDevice(gpu->device, NULL);
}

int
main(int argc, char **argv)
{
   bool device = argc == 6 && !strcmp(argv[1], "--device") && !strcmp(argv[2], "--loader") &&
                 !strcmp(argv[4], "--shader-directory");
   bool host = argc == 3 && !strcmp(argv[1], "--icd");
   if (!device && !host) {
      fprintf(stderr, "Usage: %s --icd libvulkan_radish.so\n"
                      "       %s --device --loader libvulkan.so.1 --shader-directory DIR\n", argv[0], argv[0]);
      return 2;
   }
   const char *library_path = host ? argv[2] : argv[3];
   void *library = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
   if (!library) {
      fprintf(stderr, "dlopen(%s): %s\n", library_path, dlerror());
      return 1;
   }
   get_instance_proc = (PFN_vkGetInstanceProcAddr)dlsym(library,
                          host ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr");
   REQUIRE(get_instance_proc);
#define LOAD_GLOBAL(name) do { \
   vk##name = (PFN_vk##name)get_instance_proc(VK_NULL_HANDLE, "vk" #name); REQUIRE(vk##name); \
} while (0);
   GLOBAL_FUNCTIONS(LOAD_GLOBAL)
#undef LOAD_GLOBAL
   VkInstance instance = instance_behavior(host);
   if (device) {
      VkPhysicalDeviceProperties properties;
      VkPhysicalDevice physical = select_device(instance, &properties);
      uint32_t subgroup_size = capabilities(physical, &properties);
      struct gpu gpu = {0};
      create_gpu(&gpu, physical);
      cache_behavior(&gpu, argv[5], subgroup_size);
      destroy_gpu(&gpu);
   }
   vkDestroyInstance(instance, NULL);
   REQUIRE(dlclose(library) == 0);
   puts(host ? "RADISH_ENABLEMENT_HOST PASS GPU execution not performed" : "RADISH_ENABLEMENT_DEVICE PASS");
   return 0;
}
