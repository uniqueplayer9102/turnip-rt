#include "rd_graphics_internal.h"

VKAPI_ATTR void VKAPI_CALL
rd_CmdBeginRendering(VkCommandBuffer handle, const VkRenderingInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   if (command->render || info->colorAttachmentCount > RD_MAX_RTS ||
       (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   const struct vk_properties *limits = &command->vk.base.device->physical->properties;
   uint32_t layers = info->viewMask ? util_last_bit(info->viewMask) : info->layerCount;
   if (!layers || info->layerCount > limits->maxFramebufferLayers ||
       (info->viewMask && layers > limits->maxMultiviewViewCount) ||
       !rd_area_fits(info->renderArea, limits->maxFramebufferWidth, limits->maxFramebufferHeight) ||
       (info->colorAttachmentCount && !info->pColorAttachments)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_render *render = vk_zalloc(&command->vk.pool->alloc, sizeof(*render), 8,
                                        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!render) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   util_dynarray_init(&render->draws, NULL);
   render->descriptor_arena = debug_get_option_descriptor_arena();
   render->area = info->renderArea;
   render->layers = info->viewMask ? 1 : layers;
   render->view_mask = info->viewMask;
   render->color_count = info->colorAttachmentCount;
   render->samples = 1;
   for (uint32_t i = 0; i < render->color_count; i++) {
      if (!rd_render_attachment(&render->color[i], &info->pColorAttachments[i], render->area, layers))
         goto invalid_attachment;
      if (render->color[i].view)
         render->samples = MAX2(render->samples, render->color[i].view->vk.image->samples);
   }
   if (!rd_render_attachment(&render->depth, info->pDepthAttachment, render->area, layers) ||
       !rd_render_attachment(&render->stencil, info->pStencilAttachment, render->area, layers))
      goto invalid_attachment;
   if (render->depth.view)
      render->samples = MAX2(render->samples, render->depth.view->vk.image->samples);
   if (render->stencil.view)
      render->samples = MAX2(render->samples, render->stencil.view->vk.image->samples);
   /* Tag after the view/enums have been copied. The runtime-only flag avoids
    * mistaking an application's dynamic render inside a pass for lowering. */
   if ((info->flags & VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR) &&
       !rd_render_pass_none(render, command->vk.render_pass, command->vk.subpass_idx))
      goto invalid_attachment;
   if ((info->flags & VK_RENDERING_LOCAL_READ_CONCURRENT_ACCESS_CONTROL_BIT_KHR) &&
       rd_gmem_fp16_subpass_enabled())
      rd_gmem_tag_subpass(render, &command->vk);
   if (debug_get_option_local_read_prototype() && render->gmem_subpass_role != RD_GMEM_SUBPASS_NONE) {
      const struct vk_render_pass *pass = command->vk.render_pass;
      const struct vk_subpass *src = &pass->subpasses[0], *dst = &pass->subpasses[1];
      /* InputAttachmentIndex 0 selects the producer, whereas output location
       * 0 selects the other image. Unsupported layouts fall back to sysmem. */
      if (!rd_local_read_pattern_valid(src->color_attachments[0].layout,
                                      dst->input_attachments[0].layout,
                                      dst->color_attachments[0].layout, 0, 0))
         render->gmem_subpass_role = RD_GMEM_SUBPASS_NONE;
   }
   struct rd_command *recorded = rd_command_append(command, RD_CMD_RENDER);
   if (!recorded) {
      rd_render_free(command, render);
      return;
   }
   recorded->render = render;
   command->render = render;
   /* load-op clears: internal clear draws at the start of the render */
   for (uint32_t i = 0; i < render->color_count; i++) {
      if (render->color[i].view && render->color[i].load == VK_ATTACHMENT_LOAD_OP_CLEAR &&
          !rd_render_add_clear(command, render, render->area, i, 0, render->color[i].clear,
                               0, render->layers))
         return;
   }
   VkImageAspectFlags ds_aspects = 0;
   VkClearValue ds_value = {0};
   if (render->depth.view && render->depth.load == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      ds_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
      ds_value.depthStencil.depth = render->depth.clear.depthStencil.depth;
   }
   if (render->stencil.view && render->stencil.load == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      ds_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
      ds_value.depthStencil.stencil = render->stencil.clear.depthStencil.stencil;
   }
   if (ds_aspects &&
       !rd_render_add_clear(command, render, render->area, -1, ds_aspects, ds_value,
                            0, render->layers))
      return;
   render->load_clear_pending = render->draws.size != 0;
   return;

invalid_attachment:
   rd_render_free(command, render);
   rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdEndRendering(VkCommandBuffer handle)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   rd_invalidate_draw_descriptor_cache(command);
   command->render = NULL;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindVertexBuffers2(VkCommandBuffer handle, uint32_t first, uint32_t count,
                         const VkBuffer *buffers, const VkDeviceSize *offsets,
                         const VkDeviceSize *sizes, const VkDeviceSize *strides)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if ((count && (!buffers || !offsets)) ||
       first > RD_MAX_VERTEX_BINDINGS || count > RD_MAX_VERTEX_BINDINGS - first || strides) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      command->vertex_buffers[first + i] = rd_buffer_from_handle(buffers[i]);
      command->vertex_offsets[first + i] = offsets[i];
      command->vertex_sizes[first + i] = sizes ? sizes[i] : VK_WHOLE_SIZE;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindVertexBuffers(VkCommandBuffer handle, uint32_t first, uint32_t count,
                        const VkBuffer *buffers, const VkDeviceSize *offsets)
{
   rd_CmdBindVertexBuffers2(handle, first, count, buffers, offsets, NULL, NULL);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBindIndexBuffer(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                      VkIndexType type)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_buffer, indices, buffer);
   if ((type != VK_INDEX_TYPE_UINT16 && type != VK_INDEX_TYPE_UINT32) ||
       !indices || !indices->memory || !(indices->vk.usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ||
       offset >= indices->vk.size || offset % (type == VK_INDEX_TYPE_UINT16 ? 2 : 4)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   command->index_buffer = indices;
   command->index_offset = offset;
   command->index_type = type;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDraw(VkCommandBuffer handle, uint32_t vertex_count, uint32_t instance_count,
           uint32_t first_vertex, uint32_t first_instance)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!vertex_count || !instance_count)
      return;
   struct rd_draw *draw = rd_record_draw(command, true);
   if (!draw)
      return;
   draw->vertex_count = vertex_count;
   draw->instance_count = instance_count;
   draw->first_vertex = first_vertex;
   draw->first_instance = first_instance;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndexed(VkCommandBuffer handle, uint32_t index_count, uint32_t instance_count,
                  uint32_t first_index, int32_t vertex_offset, uint32_t first_instance)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!index_count || !instance_count)
      return;
   if (!command->index_buffer) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw *draw = rd_record_draw(command, true);
   if (!draw)
      return;
   draw->indexed = true;
   draw->vertex_count = index_count;
   draw->instance_count = instance_count;
   draw->first_index = first_index;
   draw->vertex_offset = vertex_offset;
   draw->first_instance = first_instance;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawMultiEXT(VkCommandBuffer handle, uint32_t draw_count,
                  const VkMultiDrawInfoEXT *vertex_info, uint32_t instance_count,
                  uint32_t first_instance, uint32_t stride)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!draw_count || !instance_count)
      return;
   if (!vertex_info || !rd_multi_draw_args_valid(draw_count, stride, sizeof(*vertex_info))) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw state;
   bool initialized = false;
   uint32_t i = 0;
   vk_foreach_multi_draw(info, i, vertex_info, draw_count, stride) {
      if (!info->vertexCount)
         continue;
      struct rd_draw *draw = rd_record_multi_draw(command, &state, &initialized);
      if (!draw)
         return;
      draw->vertex_count = info->vertexCount;
      draw->instance_count = instance_count;
      draw->first_vertex = info->firstVertex;
      draw->first_instance = first_instance;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawMultiIndexedEXT(VkCommandBuffer handle, uint32_t draw_count,
                         const VkMultiDrawIndexedInfoEXT *index_info,
                         uint32_t instance_count, uint32_t first_instance,
                         uint32_t stride, const int32_t *vertex_offset)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!draw_count || !instance_count)
      return;
   if (!index_info || !rd_multi_draw_args_valid(draw_count, stride, sizeof(*index_info))) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_draw state;
   bool initialized = false;
   uint32_t i = 0;
   vk_foreach_multi_draw_indexed(info, i, index_info, draw_count, stride) {
      if (!info->indexCount)
         continue;
      if (!command->index_buffer) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_draw *draw = rd_record_multi_draw(command, &state, &initialized);
      if (!draw)
         return;
      draw->indexed = true;
      draw->vertex_count = info->indexCount;
      draw->instance_count = instance_count;
      draw->first_index = info->firstIndex;
      draw->vertex_offset = vertex_offset ? *vertex_offset : info->vertexOffset;
      draw->first_instance = first_instance;
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                   uint32_t count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, count, stride, false, VK_NULL_HANDLE, 0);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndexedIndirect(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                          uint32_t count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, count, stride, true, VK_NULL_HANDLE, 0);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndirectCount(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                        VkBuffer count_buffer, VkDeviceSize count_offset,
                        uint32_t max_draw_count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, max_draw_count, stride, false,
                      count_buffer, count_offset);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdDrawIndexedIndirectCount(VkCommandBuffer handle, VkBuffer buffer, VkDeviceSize offset,
                               VkBuffer count_buffer, VkDeviceSize count_offset,
                               uint32_t max_draw_count, uint32_t stride)
{
   rd_record_indirect(handle, buffer, offset, max_draw_count, stride, true,
                      count_buffer, count_offset);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdClearAttachments(VkCommandBuffer handle, uint32_t count, const VkClearAttachment *attachments,
                       uint32_t rect_count, const VkClearRect *rects)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   struct rd_render *render = command->render;
   if (!render && command->render_continue) {
      render = command->render = rd_render_new(command);
      if (!render)
         return;
      render->continued = true;
   }
   if (!render || (count && !attachments) || (rect_count && !rects)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   uint32_t colors = render->continued ? command->inherit_color_count : render->color_count;
   for (uint32_t i = 0; i < count; i++) {
      if ((attachments[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) &&
          attachments[i].colorAttachment >= MIN2(colors, RD_MAX_RTS)) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
   }
   for (uint32_t r = 0; r < rect_count; r++) {
      uint32_t first = rects[r].baseArrayLayer, layers = rects[r].layerCount;
      if (!layers || (!render->continued && !rd_clear_rect_fits(render, rects[r].rect, first, layers)) ||
          (render->continued && command->inherit_view_mask && (first || layers != 1))) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      for (uint32_t i = 0; i < count; i++) {
         const VkClearAttachment *a = &attachments[i];
         if (a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            if (!rd_render_add_clear(command, render, rects[r].rect, a->colorAttachment, 0,
                                     a->clearValue, first, layers))
               return;
         } else {
            if (!rd_render_add_clear(command, render, rects[r].rect, -1, a->aspectMask,
                                     a->clearValue, first, layers))
               return;
         }
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdBlitImage2(VkCommandBuffer handle, const VkBlitImageInfo2 *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   VK_FROM_HANDLE(rd_image, src, info->srcImage);
   VK_FROM_HANDLE(rd_image, dst, info->dstImage);
   VkFormatFeatureFlags src_features = VK_FORMAT_FEATURE_BLIT_SRC_BIT;
   if (info->filter == VK_FILTER_LINEAR)
      src_features |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   if (!rd_meta_images_valid(command, src, info->srcImageLayout, dst, info->dstImageLayout) ||
       (info->regionCount && !info->pRegions) || src->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT || rd_format_type(src->vk.format) != rd_format_type(dst->vk.format) ||
       (info->filter != VK_FILTER_NEAREST && info->filter != VK_FILTER_LINEAR) ||
       (rd_meta_format_features(command, src) & src_features) != src_features ||
       !(rd_meta_format_features(command, dst) & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageBlit2 *r = &info->pRegions[i];
      uint32_t src_layers, dst_layers;
      VkExtent3D se, de;
      if (!rd_meta_subresource(&src->vk, &r->srcSubresource, &src_layers, &se) ||
          !rd_meta_subresource(&dst->vk, &r->dstSubresource, &dst_layers, &de) ||
          src_layers != dst_layers || !rd_offset_fits(se, r->srcOffsets[0]) ||
          !rd_offset_fits(se, r->srcOffsets[1]) || !rd_offset_fits(de, r->dstOffsets[0]) ||
          !rd_offset_fits(de, r->dstOffsets[1])) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_SCALED;
      blit->src = src;
      blit->dst = dst;
      blit->src_level = r->srcSubresource.mipLevel;
      blit->dst_level = r->dstSubresource.mipLevel;
      blit->src_layer = r->srcSubresource.baseArrayLayer;
      blit->dst_layer = r->dstSubresource.baseArrayLayer;
      blit->layers = src_layers;
      blit->filter = info->filter;
      blit->aspects = r->srcSubresource.aspectMask;
      rd_offsets(blit->src_offsets, r->srcOffsets);
      rd_offsets(blit->dst_offsets, r->dstOffsets);
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdResolveImage2(VkCommandBuffer handle, const VkResolveImageInfo2 *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   VK_FROM_HANDLE(rd_image, src, info->srcImage);
   VK_FROM_HANDLE(rd_image, dst, info->dstImage);
   if (!rd_meta_images_valid(command, src, info->srcImageLayout, dst, info->dstImageLayout) ||
       (info->regionCount && !info->pRegions) || src->vk.samples != VK_SAMPLE_COUNT_4_BIT ||
       dst->vk.samples != VK_SAMPLE_COUNT_1_BIT || src->vk.format != dst->vk.format ||
       !(rd_meta_format_features(command, dst) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageResolve2 *r = &info->pRegions[i];
      uint32_t src_layers, dst_layers;
      VkExtent3D se, de;
      if (!rd_meta_subresource(&src->vk, &r->srcSubresource, &src_layers, &se) ||
          !rd_meta_subresource(&dst->vk, &r->dstSubresource, &dst_layers, &de) ||
          src_layers != dst_layers || !rd_resolve_box_fits(se, r->srcOffset, r->extent) ||
          !rd_resolve_box_fits(de, r->dstOffset, r->extent)) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_RESOLVE;
      blit->src = src;
      blit->dst = dst;
      blit->src_level = r->srcSubresource.mipLevel;
      blit->dst_level = r->dstSubresource.mipLevel;
      blit->src_layer = r->srcSubresource.baseArrayLayer;
      blit->dst_layer = r->dstSubresource.baseArrayLayer;
      blit->layers = src_layers;
      blit->aspects = r->srcSubresource.aspectMask;
      VkOffset3D src_offsets[2] = { r->srcOffset, { r->srcOffset.x + r->extent.width,
         r->srcOffset.y + r->extent.height, r->srcOffset.z + r->extent.depth } };
      VkOffset3D dst_offsets[2] = { r->dstOffset, { r->dstOffset.x + r->extent.width,
         r->dstOffset.y + r->extent.height, r->dstOffset.z + r->extent.depth } };
      rd_offsets(blit->src_offsets, src_offsets);
      rd_offsets(blit->dst_offsets, dst_offsets);
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdClearDepthStencilImage(VkCommandBuffer handle, VkImage image_handle, VkImageLayout layout,
                             const VkClearDepthStencilValue *value, uint32_t count,
                             const VkImageSubresourceRange *ranges)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(rd_image, image, image_handle);
   if (command->render || command->render_continue || !image || !value || (count && !ranges) ||
       (layout != VK_IMAGE_LAYOUT_GENERAL && layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      if (!rd_clear_ds_range_valid(&image->vk, &ranges[i])) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
      struct rd_command *recorded = rd_command_append(command, RD_CMD_BLIT);
      if (!recorded)
         return;
      struct rd_blit *blit = &recorded->blit;
      blit->kind = RD_BLIT_CLEAR_DS;
      blit->dst = image;
      blit->dst_level = ranges[i].baseMipLevel;
      blit->levels = vk_image_subresource_level_count(&image->vk, &ranges[i]);
      blit->dst_layer = ranges[i].baseArrayLayer;
      blit->layers = vk_image_subresource_layer_count(&image->vk, &ranges[i]);
      blit->aspects = ranges[i].aspectMask;
      blit->clear = *value;
   }
}

