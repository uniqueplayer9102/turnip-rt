#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(call) do { VkResult r=(call); if(r!=VK_SUCCESS) { fprintf(stderr,"%s: %d\n",#call,r); exit(1); } } while(0)
struct buffer {
   VkBuffer buffer;
   VkDeviceMemory memory;
   VkDeviceSize size;
   VkDeviceSize binding_offset;
   void *mapping;
   uint32_t *words;
   bool coherent;
};

struct context {
   VkInstance instance; VkPhysicalDevice physical;
   VkPhysicalDeviceMemoryProperties memory; VkDevice device; VkQueue queue;
   uint32_t family; VkPipelineLayout layout;
};
static void *allocate(size_t bytes) {
   void *p=malloc(bytes); if(!p) exit(1); return p;
}
static void unsupported(const char *reason) {
   printf("RADISH_UBO_UNSUPPORTED %s\n",reason); exit(3);
}
static void select_device(struct context *ctx) {
   VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_1};
   VkInstanceCreateInfo ci={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
   CHECK(vkCreateInstance(&ci,NULL,&ctx->instance));
   uint32_t n=0; CHECK(vkEnumeratePhysicalDevices(ctx->instance,&n,NULL));
   VkPhysicalDevice *devices=allocate(n*sizeof(*devices));
   CHECK(vkEnumeratePhysicalDevices(ctx->instance,&n,devices));
   for(uint32_t i=0;i<n && !ctx->physical;i++) {
      VkPhysicalDeviceProperties prop; vkGetPhysicalDeviceProperties(devices[i],&prop);
      if(strncmp(prop.deviceName,"Radish ",7)) continue;
      uint32_t count=0; vkGetPhysicalDeviceQueueFamilyProperties(devices[i],&count,NULL);
      VkQueueFamilyProperties *queues=allocate(count*sizeof(*queues));
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i],&count,queues);
      for(uint32_t j=0;j<count;j++) if(queues[j].queueCount && (queues[j].queueFlags&VK_QUEUE_COMPUTE_BIT)) {
         ctx->physical=devices[i]; ctx->family=j;
         printf("RADISH_UBO_DEVICE name=%s\n",prop.deviceName); break;
      }
      free(queues);
   }
   free(devices); if(!ctx->physical) unsupported("requires Radish compute");
   uint32_t count=0; CHECK(vkEnumerateDeviceExtensionProperties(ctx->physical,NULL,&count,NULL));
   VkExtensionProperties *ext=allocate(count*sizeof(*ext));
   CHECK(vkEnumerateDeviceExtensionProperties(ctx->physical,NULL,&count,ext));
   bool found=false; for(uint32_t i=0;i<count;i++) if(!strcmp(ext[i].extensionName,VK_KHR_UNIFORM_BUFFER_STANDARD_LAYOUT_EXTENSION_NAME)) found=true;
   free(ext); if(!found) unsupported("extension absent (set RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT=1)");
   VkPhysicalDeviceUniformBufferStandardLayoutFeatures feature={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES};
   VkPhysicalDeviceFeatures2 features={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&feature};
   vkGetPhysicalDeviceFeatures2(ctx->physical,&features); if(!feature.uniformBufferStandardLayout) unsupported("feature absent");
   float priority=1; VkDeviceQueueCreateInfo queue={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=ctx->family,.queueCount=1,.pQueuePriorities=&priority};
   const char *name=VK_KHR_UNIFORM_BUFFER_STANDARD_LAYOUT_EXTENSION_NAME;
   VkDeviceCreateInfo dc={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&feature,.queueCreateInfoCount=1,.pQueueCreateInfos=&queue,.enabledExtensionCount=1,.ppEnabledExtensionNames=&name};
   CHECK(vkCreateDevice(ctx->physical,&dc,NULL,&ctx->device));
   vkGetDeviceQueue(ctx->device,ctx->family,0,&ctx->queue);
   vkGetPhysicalDeviceMemoryProperties(ctx->physical,&ctx->memory);
}
static struct buffer
create_buffer(struct context *ctx, VkDeviceSize size, VkBufferUsageFlags usage)
{
   struct buffer buffer = { .size = size };
   VkBufferCreateInfo create = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   CHECK(vkCreateBuffer(ctx->device, &create, NULL, &buffer.buffer));
   VkMemoryRequirements requirements;
   vkGetBufferMemoryRequirements(ctx->device, buffer.buffer, &requirements);
   uint32_t type = UINT32_MAX;
   for (uint32_t i = 0; i < ctx->memory.memoryTypeCount; i++) {
      VkMemoryPropertyFlags flags = ctx->memory.memoryTypes[i].propertyFlags;
      if (!(requirements.memoryTypeBits & (1u << i)) ||
          !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
         continue;
      if (type == UINT32_MAX)
         type = i;
      if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
         type = i;
         break;
      }
   }
   if (type == UINT32_MAX) {
      fprintf(stderr, "No compatible HOST_VISIBLE memory for probe buffer\n");
      exit(1);
   }
   buffer.coherent = ctx->memory.memoryTypes[type].propertyFlags &
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   // Deliberately bind away from the beginning of the allocation. This is
   // distinct from the nonzero descriptor and vkCmdDispatchIndirect offsets.
   buffer.binding_offset = requirements.alignment;
   VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = buffer.binding_offset + requirements.size,
      .memoryTypeIndex = type,
   };
   CHECK(vkAllocateMemory(ctx->device, &allocation, NULL, &buffer.memory));
   CHECK(vkBindBufferMemory(ctx->device, buffer.buffer, buffer.memory,
                           buffer.binding_offset));
   CHECK(vkMapMemory(ctx->device, buffer.memory, 0, VK_WHOLE_SIZE, 0,
                    &buffer.mapping));
   buffer.words = (uint32_t *)((uint8_t *)buffer.mapping + buffer.binding_offset);
   printf("RADISH_UBO_MEMORY bytes=%llu binding_offset=%llu coherent=%u\n",
          (unsigned long long)size, (unsigned long long)buffer.binding_offset,
          buffer.coherent);
   return buffer;
}

static void
sync_mapping(struct context *ctx, const struct buffer *buffer, bool invalidate)
{
   if (buffer->coherent)
      return;
   // Mapping and synchronizing the whole allocation also satisfies the
   // nonCoherentAtomSize alignment rules for every nonzero binding offset.
   VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
      .memory = buffer->memory,
      .offset = 0,
      .size = VK_WHOLE_SIZE,
   };
   if (invalidate)
      CHECK(vkInvalidateMappedMemoryRanges(ctx->device, 1, &range));
   else
      CHECK(vkFlushMappedMemoryRanges(ctx->device, 1, &range));
}

static VkPipeline
create_pipeline(struct context *ctx, const char *path)
{
   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      exit(1);
   }
   if (fseek(file, 0, SEEK_END) != 0) {
      perror(path);
      exit(1);
   }
   long length = ftell(file);
   if (length <= 0 || length % 4 || fseek(file, 0, SEEK_SET) != 0) {
      fprintf(stderr, "Invalid SPIR-V file: %s\n", path);
      exit(1);
   }
   uint32_t *code = allocate((size_t)length);
   if (fread(code, 1, (size_t)length, file) != (size_t)length) {
      fprintf(stderr, "Cannot read SPIR-V file: %s\n", path);
      exit(1);
   }
   fclose(file);
   VkShaderModuleCreateInfo shader_info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = (size_t)length,
      .pCode = code,
   };
   VkShaderModule shader;
   CHECK(vkCreateShaderModule(ctx->device, &shader_info, NULL, &shader));
   free(code);
   VkComputePipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .module = shader,
         .pName = "main",
      },
      .layout = ctx->layout,
   };
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(ctx->device, VK_NULL_HANDLE, 1,
                                 &pipeline_info, NULL, &pipeline));
   vkDestroyShaderModule(ctx->device, shader, NULL);
   return pipeline;
}

static void
destroy_buffer(struct context *ctx, struct buffer *buffer)
{
   vkUnmapMemory(ctx->device, buffer->memory);
   vkDestroyBuffer(ctx->device, buffer->buffer, NULL);
   vkFreeMemory(ctx->device, buffer->memory, NULL);
}

#include "radish_ubo_layout_oracle.h"

static void
trial(struct context *ctx, const char *shader, bool compact, bool dynamic)
{
   VkPhysicalDeviceProperties properties;
   vkGetPhysicalDeviceProperties(ctx->physical,&properties);
   VkDeviceSize alignment=properties.limits.minUniformBufferOffsetAlignment;
   if(!alignment) alignment=1;
   if(alignment>UINT32_MAX/4) unsupported("unrepresentable dynamic alignment");
   uint32_t descriptor_offset=(uint32_t)alignment;
   uint32_t dynamic_offset=dynamic?(uint32_t)alignment:0;
   VkDeviceSize base=descriptor_offset+dynamic_offset;
   struct buffer input=create_buffer(ctx,base+320,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   struct buffer output=create_buffer(ctx,128,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(input.words,0xa5,input.size); memset(output.words,0xcd,output.size);
   unsigned offsets[30]; if(ubo_offsets(compact,offsets)!=30) exit(1);
   for(unsigned i=0;i<30;i++) {
      uint32_t value=0x3f000000u+i*0x101u;
      memcpy((uint8_t *)input.words+base+offsets[i],&value,4);
   }
   sync_mapping(ctx,&input,false); sync_mapping(ctx,&output,false);
   VkDescriptorType type=dynamic?VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   VkDescriptorSetLayoutBinding bindings[2]={
      {.binding=0,.descriptorType=type,.descriptorCount=1,.stageFlags=VK_SHADER_STAGE_COMPUTE_BIT},
      {.binding=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.descriptorCount=1,.stageFlags=VK_SHADER_STAGE_COMPUTE_BIT}};
   VkDescriptorSetLayoutCreateInfo sl={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=2,.pBindings=bindings};
   VkDescriptorSetLayout set_layout; CHECK(vkCreateDescriptorSetLayout(ctx->device,&sl,NULL,&set_layout));
   VkPipelineLayoutCreateInfo pl={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&set_layout};
   CHECK(vkCreatePipelineLayout(ctx->device,&pl,NULL,&ctx->layout));
   VkPipeline pipeline=create_pipeline(ctx,shader);
   VkDescriptorPoolSize sizes[2]={{type,1},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1}};
   VkDescriptorPoolCreateInfo pc={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=2,.pPoolSizes=sizes};
   VkDescriptorPool pool; CHECK(vkCreateDescriptorPool(ctx->device,&pc,NULL,&pool));
   VkDescriptorSetAllocateInfo sa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&set_layout};
   VkDescriptorSet set; CHECK(vkAllocateDescriptorSets(ctx->device,&sa,&set));
   VkDescriptorBufferInfo buffers[2]={{input.buffer,descriptor_offset,compact?120:304},{output.buffer,0,128}};
   VkWriteDescriptorSet writes[2]={0};
   for(unsigned i=0;i<2;i++) writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,.dstBinding=i,.descriptorCount=1,.descriptorType=bindings[i].descriptorType,.pBufferInfo=&buffers[i]};
   vkUpdateDescriptorSets(ctx->device,2,writes,0,NULL);
   VkCommandPoolCreateInfo cp={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=ctx->family};
   VkCommandPool command_pool; CHECK(vkCreateCommandPool(ctx->device,&cp,NULL,&command_pool));
   VkCommandBufferAllocateInfo ca={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=command_pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
   VkCommandBuffer command; CHECK(vkAllocateCommandBuffers(ctx->device,&ca,&command));
   VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   CHECK(vkBeginCommandBuffer(command,&begin));
   vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,0,NULL,0,NULL,0,NULL);
   vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
   vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,ctx->layout,0,1,&set,dynamic?1:0,dynamic?&dynamic_offset:NULL);
   vkCmdDispatch(command,1,1,1);
   VkMemoryBarrier barrier={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,NULL,0,NULL);
   CHECK(vkEndCommandBuffer(command));
   VkFenceCreateInfo fc={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; CHECK(vkCreateFence(ctx->device,&fc,NULL,&fence));
   VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&command};
   CHECK(vkQueueSubmit(ctx->queue,1,&submit,fence));
   CHECK(vkWaitForFences(ctx->device,1,&fence,VK_TRUE,10000000000ull));
   sync_mapping(ctx,&output,true);
   for(unsigned i=0;i<32;i++) {
      uint32_t expected=i<30?0x3f000000u+i*0x101u:0xcdcdcdcdu;
      if(output.words[i]!=expected) { fprintf(stderr,"RADISH_UBO_FAIL layout=%u dynamic=%u word=%u got=%x expected=%x\n",compact?430:140,dynamic,i,output.words[i],expected); exit(1); }
   }
   printf("RADISH_UBO_READBACK PASS layout=%u dynamic=%u words=30 guards=2\n",compact?430:140,dynamic);
   vkDestroyFence(ctx->device,fence,NULL); vkDestroyCommandPool(ctx->device,command_pool,NULL);
   vkDestroyDescriptorPool(ctx->device,pool,NULL); vkDestroyPipeline(ctx->device,pipeline,NULL);
   vkDestroyPipelineLayout(ctx->device,ctx->layout,NULL); vkDestroyDescriptorSetLayout(ctx->device,set_layout,NULL);
   destroy_buffer(ctx,&input); destroy_buffer(ctx,&output);
}

int main(int argc,char **argv)
{
   if(argc!=3) { fprintf(stderr,"usage: radish_ubo_layout_probe std140.spv std430.spv\n"); return 1; }
   struct context ctx={0}; select_device(&ctx);
   for(unsigned dynamic=0;dynamic<2;dynamic++) for(unsigned compact=0;compact<2;compact++)
      trial(&ctx,argv[compact+1],compact,dynamic);
   puts("RADISH_UBO_GPU_READBACK PASS cases=4");
   vkDestroyDevice(ctx.device,NULL); vkDestroyInstance(ctx.instance,NULL); return 0;
}
