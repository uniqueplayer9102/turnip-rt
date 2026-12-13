/* SPDX-License-Identifier: MIT */
/* AI-generated GPU-free test: link the actual Mesa runtime, not extracted
 * or stubbed bodies. Keep assertions active even in release builds. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_alloc.h"
#include "vk_common_entrypoints.h"
#include "vk_command_buffer.h"
#include "vk_device.h"
#include "vk_framebuffer.h"
#include "vk_image.h"
#include "vk_render_pass.h"

static VkImageView expected;
static VkImageView extended_views[3];
static bool extended_mode;
static unsigned begins, ends;
static VKAPI_ATTR void VKAPI_CALL
begin_rendering(VkCommandBuffer cmd, const VkRenderingInfo *info)
{
   if (extended_mode) {
      assert(info->colorAttachmentCount == 1 && info->layerCount == 1);
      assert(info->viewMask == 3);
      const VkRenderingAttachmentInfo *color = &info->pColorAttachments[0];
      assert(color->imageView == extended_views[0]);
      assert(color->resolveImageView == extended_views[1]);
      assert(color->resolveMode == VK_RESOLVE_MODE_AVERAGE_BIT);
      assert(color->resolveImageLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      assert(info->pDepthAttachment->imageView == extended_views[2]);
      assert(info->pStencilAttachment->imageView == extended_views[2]);
      assert(info->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
      assert(info->pDepthAttachment->clearValue.depthStencil.depth == 0.25f);
      assert(info->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
      assert(info->pDepthAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      assert(info->pStencilAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      begins++;
      return;
   }
   assert(info->colorAttachmentCount == (expected ? 1 : 0));
   if (expected) {
      assert(info->pColorAttachments[0].imageView == expected);
      assert(info->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
      assert(info->pColorAttachments[0].clearValue.color.float32[0] == 1.0f);
   }
   assert(info->layerCount == 1);
   begins++;
}
static VKAPI_ATTR void VKAPI_CALL end_rendering(VkCommandBuffer cmd) { ends++; }
static VKAPI_ATTR void VKAPI_CALL
barrier(VkCommandBuffer cmd, const VkDependencyInfo *info) { }
/* Poison storage to catch fields accidentally relying on zeroed allocation. */
static VKAPI_ATTR void *VKAPI_CALL
poison_alloc(void *data, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   void *ptr = NULL;
   if (posix_memalign(&ptr, alignment, size)) return NULL;
   memset(ptr, 0xa5, size);
   return ptr;
}
static VKAPI_ATTR void VKAPI_CALL poison_free(void *data, void *ptr) { free(ptr); }
static VKAPI_ATTR void *VKAPI_CALL
fail_alloc(void *data, size_t size, size_t alignment, VkSystemAllocationScope scope)
{ return NULL; }

int main(void)
{
   struct vk_device device = { .alloc = *vk_default_allocator() };
   vk_object_base_init(&device, &device.base, VK_OBJECT_TYPE_DEVICE);
   device.dispatch_table.CreateRenderPass2 = vk_common_CreateRenderPass2;
   device.dispatch_table.CmdBeginRenderPass2 = vk_common_CmdBeginRenderPass2;
   device.dispatch_table.CmdEndRenderPass2 = vk_common_CmdEndRenderPass2;
   device.dispatch_table.CmdBeginRendering = begin_rendering;
   device.dispatch_table.CmdEndRendering = end_rendering;
   device.dispatch_table.CmdPipelineBarrier2 = barrier;
   VkDevice handle = vk_device_to_handle(&device);
   VkAllocationCallbacks allocator = { .pfnAllocation = poison_alloc, .pfnFree = poison_free };
   VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
   VkFramebufferAttachmentImageInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .width = 16, .height = 16,
      .layerCount = 1, .viewFormatCount = 1, .pViewFormats = &format,
   };
   VkFramebufferAttachmentsCreateInfo attachments = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO,
      .attachmentImageInfoCount = 1, .pAttachmentImageInfos = &image_info,
   };
   VkAttachmentDescription desc = { .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &ref };
   VkRenderPassCreateInfo rp_info = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &desc, .subpassCount = 1, .pSubpasses = &subpass };
   VkRenderPass pass;
   assert(vk_common_CreateRenderPass(handle, &rp_info, NULL, &pass) == VK_SUCCESS);
   VkFramebufferCreateInfo fb_info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .pNext = &attachments, .flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT,
      .renderPass = pass, .attachmentCount = 1, .pAttachments = NULL,
      .width = 16, .height = 16, .layers = 1 };
   VkFramebuffer fb;
   assert(vk_common_CreateFramebuffer(handle, &fb_info, &allocator, &fb) == VK_SUCCESS);
   struct vk_framebuffer *framebuffer = vk_framebuffer_from_handle(fb);
   assert(framebuffer->attachment_count == 0);
   assert(framebuffer->flags == VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT);
   assert(framebuffer->width == 16 && framebuffer->height == 16 && framebuffer->layers == 1);
   /* Legacy secondary inheritance comes from the pass, not create-time views.
    * Radish records continued draws and merges them into the primary render;
    * it does not use the view-dependent resume helper. */
   VkCommandBufferInheritanceInfo inheritance = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
      .renderPass = pass, .framebuffer = fb, .subpass = 0 };
   VkCommandBufferBeginInfo secondary_begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
      .pInheritanceInfo = &inheritance };
   const VkCommandBufferInheritanceRenderingInfo *inherited =
      vk_get_command_buffer_inheritance_rendering_info(
         VK_COMMAND_BUFFER_LEVEL_SECONDARY, &secondary_begin);
   assert(inherited && inherited->colorAttachmentCount == 1);
   assert(inherited->pColorAttachmentFormats[0] == format);
   struct vk_gcbiarr_data resume;
   assert(vk_get_command_buffer_inheritance_as_rendering_resume(
      VK_COMMAND_BUFFER_LEVEL_SECONDARY, &secondary_begin, &resume) == NULL);
   VkAllocationCallbacks failure = allocator;
   failure.pfnAllocation = fail_alloc;
   VkFramebuffer unused;
   assert(vk_common_CreateFramebuffer(handle, &fb_info, &failure, &unused) == VK_ERROR_OUT_OF_HOST_MEMORY);
   vk_common_DestroyFramebuffer(handle, VK_NULL_HANDLE, NULL);

   struct vk_image images[2] = {0};
   struct vk_image_view views[2] = {0};
   struct vk_command_buffer command = {0};
   vk_object_base_init(&device, &command.base, VK_OBJECT_TYPE_COMMAND_BUFFER);
   VkCommandBuffer cmd = vk_command_buffer_to_handle(&command);
   VkSubpassBeginInfo sp_begin = { .sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO };
   VkSubpassEndInfo sp_end = { .sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO };
   VkClearValue clear = { .color = {{1,0,0,1}} };
   for (unsigned i = 0; i < 2; i++) {
      vk_object_base_init(&device, &images[i].base, VK_OBJECT_TYPE_IMAGE);
      images[i].samples = VK_SAMPLE_COUNT_1_BIT;
      images[i].image_type = VK_IMAGE_TYPE_2D;
      images[i].extent = (VkExtent3D){16,16,1};
      images[i].array_layers = 1;
      vk_object_base_init(&device, &views[i].base, VK_OBJECT_TYPE_IMAGE_VIEW);
      views[i].image = &images[i];
      views[i].format = format;
      views[i].aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      views[i].usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      views[i].layer_count = 1;
      views[i].extent = images[i].extent;
      expected = vk_image_view_to_handle(&views[i]);
      VkRenderPassAttachmentBeginInfo attach_begin = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO,
         .attachmentCount = 1, .pAttachments = &expected };
      VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .pNext = &attach_begin, .renderPass = pass, .framebuffer = fb,
         .renderArea = {{0,0},{16,16}}, .clearValueCount = 1, .pClearValues = &clear };
      if (i == 0)
         vk_common_CmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
      else
         vk_common_CmdBeginRenderPass2(cmd, &begin, &sp_begin);
      assert(command.attachments[0].image_view == &views[i]);
      if (i == 0)
         vk_common_CmdEndRenderPass(cmd);
      else
         vk_common_CmdEndRenderPass2(cmd, &sp_end);
      assert(command.render_pass == NULL && command.attachments == NULL);
   }
   assert(begins == 2 && ends == 2);
   /* The regular framebuffer path must still retain its create-time views. */
   fb_info.flags = 0;
   fb_info.pNext = NULL;
   fb_info.pAttachments = &expected;
   VkFramebuffer regular;
   assert(vk_common_CreateFramebuffer(handle, &fb_info, &allocator, &regular) == VK_SUCCESS);
   assert(vk_framebuffer_from_handle(regular)->attachment_count == 1);
   assert(vk_framebuffer_from_handle(regular)->attachments[0] == expected);
   vk_common_DestroyFramebuffer(handle, regular, &allocator);
   vk_common_DestroyFramebuffer(handle, fb, &allocator);
   vk_common_DestroyRenderPass(handle, pass, NULL);

   /* Zero attachments: no begin-info chain, no stored views, poisoned alloc. */
   rp_info.attachmentCount = 0;
   rp_info.pAttachments = NULL;
   subpass.colorAttachmentCount = 0;
   subpass.pColorAttachments = NULL;
   assert(vk_common_CreateRenderPass(handle, &rp_info, NULL, &pass) == VK_SUCCESS);
   fb_info.flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT;
   fb_info.renderPass = pass;
   fb_info.attachmentCount = 0;
   fb_info.pAttachments = NULL;
   assert(vk_common_CreateFramebuffer(handle, &fb_info, &allocator, &fb) == VK_SUCCESS);
   assert(vk_framebuffer_from_handle(fb)->attachment_count == 0);
   expected = VK_NULL_HANDLE;
   VkRenderPassBeginInfo empty = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass, .framebuffer = fb, .renderArea = {{0,0},{16,16}} };
   vk_common_CmdBeginRenderPass(cmd, &empty, VK_SUBPASS_CONTENTS_INLINE);
   vk_common_CmdEndRenderPass(cmd);
   assert(begins == 3 && ends == 3);
   vk_common_DestroyFramebuffer(handle, fb, &allocator);
   vk_common_DestroyRenderPass(handle, pass, NULL);
   /* Simultaneous color resolve, separate DS ops and two-view lowering.
    * Swap every begin-time attachment on the same imageless framebuffer. */
   VkAttachmentDescription ext_desc[3] = {
      { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_4_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
      { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
      { .format = VK_FORMAT_D24_UNORM_S8_UINT, .samples = VK_SAMPLE_COUNT_4_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL }
   };
   VkAttachmentReference ext_refs[3] = {
      {0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {1,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {2,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}
   };
   VkSubpassDescription ext_sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &ext_refs[0],
      .pResolveAttachments = &ext_refs[1], .pDepthStencilAttachment = &ext_refs[2] };
   uint32_t view_mask = 3;
   VkRenderPassMultiviewCreateInfo multiview = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
      .subpassCount = 1, .pViewMasks = &view_mask };
   rp_info.pNext = &multiview;
   rp_info.attachmentCount = 3;
   rp_info.pAttachments = ext_desc;
   rp_info.pSubpasses = &ext_sub;
   assert(vk_common_CreateRenderPass(handle, &rp_info, NULL, &pass) == VK_SUCCESS);
   VkFramebufferAttachmentImageInfo ext_infos[3];
   for (unsigned a = 0; a < 3; a++) {
      ext_infos[a] = image_info;
      ext_infos[a].layerCount = 2;
      ext_infos[a].pViewFormats = &ext_desc[a].format;
      ext_infos[a].usage = a == 2 ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   }
   attachments.attachmentImageInfoCount = 3;
   attachments.pAttachmentImageInfos = ext_infos;
   fb_info.pNext = &attachments;
   fb_info.renderPass = pass;
   fb_info.attachmentCount = 3;
   assert(vk_common_CreateFramebuffer(handle, &fb_info, &allocator, &fb) == VK_SUCCESS);
   struct vk_image ext_images[2][3] = {0};
   struct vk_image_view ext_image_views[2][3] = {0};
   extended_mode = true;
   VkClearValue ext_clears[3] = {
      { .color = {{1,0,0,1}} }, { .color = {{0,0,0,1}} }, { .depthStencil = {.25f,7} }
   };
   for (unsigned trial = 0; trial < 4; trial++) {
      unsigned slot = trial % 2;
      for (unsigned a = 0; a < 3; a++) {
         struct vk_image *im = &ext_images[slot][a];
         struct vk_image_view *view = &ext_image_views[slot][a];
         if (trial < 2) {
            vk_object_base_init(&device, &im->base, VK_OBJECT_TYPE_IMAGE);
            im->samples = ext_desc[a].samples;
            im->image_type = VK_IMAGE_TYPE_2D;
            im->extent = (VkExtent3D){16,16,1};
            im->array_layers = 3;
            vk_object_base_init(&device, &view->base, VK_OBJECT_TYPE_IMAGE_VIEW);
            view->image = im;
            view->format = ext_desc[a].format;
            view->aspects = a == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            view->usage = ext_infos[a].usage;
            view->base_array_layer = slot;
            view->layer_count = 2;
            view->extent = im->extent;
         }
         extended_views[a] = vk_image_view_to_handle(view);
      }
      VkRenderPassAttachmentBeginInfo ext_begin = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO,
         .attachmentCount = 3, .pAttachments = extended_views };
      VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .pNext = &ext_begin, .renderPass = pass, .framebuffer = fb,
         .renderArea = {{0,0},{16,16}}, .clearValueCount = 3, .pClearValues = ext_clears };
      vk_common_CmdBeginRenderPass2(cmd, &begin, &sp_begin);
      for (unsigned a = 0; a < 3; a++)
         assert(command.attachments[a].image_view == &ext_image_views[slot][a]);
      vk_common_CmdEndRenderPass2(cmd, &sp_end);
      assert(command.attachments == NULL);
   }
   assert(begins == 7 && ends == 7);
   extended_mode = false;
   vk_common_DestroyFramebuffer(handle, fb, &allocator);
   vk_common_DestroyRenderPass(handle, pass, NULL);
   for (unsigned slot = 0; slot < 2; slot++) for (unsigned a = 0; a < 3; a++) {
      vk_object_base_finish(&ext_image_views[slot][a].base);
      vk_object_base_finish(&ext_images[slot][a].base);
   }
   for (unsigned i = 0; i < 2; i++) {
      vk_object_base_finish(&views[i].base);
      vk_object_base_finish(&images[i].base);
   }
   vk_object_base_finish(&command.base);
   puts("IMAGELESS_RUNTIME PASS: poisoned allocation, OOM, stored views, begin-time distinct views, clear/DS load-store lowering, MSAA resolve and multiview");
   return 0;
}
