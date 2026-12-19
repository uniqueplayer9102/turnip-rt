#include "rd_graphics_internal.h"

/* --- recording ---------------------------------------------------------------- */

bool
rd_meta_subresource(const struct vk_image *image, const VkImageSubresourceLayers *sub,
                    uint32_t *layers, VkExtent3D *extent)
{
   if (image->aspects != VK_IMAGE_ASPECT_COLOR_BIT || sub->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       sub->mipLevel >= image->mip_levels || sub->baseArrayLayer >= image->array_layers)
      return false;
   *layers = vk_image_subresource_layer_count(image, sub);
   if (!*layers || *layers > image->array_layers - sub->baseArrayLayer)
      return false;
   *extent = vk_image_mip_level_extent(image, sub->mipLevel);
   return true;
}

bool
rd_offset_fits(VkExtent3D limit, VkOffset3D offset)
{
   return (uint32_t)offset.x <= limit.width && (uint32_t)offset.y <= limit.height &&
          (uint32_t)offset.z <= limit.depth;
}

bool
rd_resolve_box_fits(VkExtent3D limit, VkOffset3D offset, VkExtent3D size)
{
   return rd_offset_fits(limit, offset) && size.width && size.height && size.depth &&
          size.width <= limit.width - offset.x && size.height <= limit.height - offset.y &&
          size.depth <= limit.depth - offset.z;
}

bool
rd_meta_images_valid(const struct rd_command_buffer *cmd, const struct rd_image *src,
                     VkImageLayout src_layout, const struct rd_image *dst, VkImageLayout dst_layout)
{
   return !cmd->render && !cmd->render_continue && src && dst &&
          (src->vk.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
          (dst->vk.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
          (src_layout == VK_IMAGE_LAYOUT_GENERAL || src_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) &&
          (dst_layout == VK_IMAGE_LAYOUT_GENERAL || dst_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
}

VkFormatFeatureFlags
rd_meta_format_features(struct rd_command_buffer *cmd, const struct rd_image *image)
{
   VkFormatProperties2 props = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2 };
   rd_GetPhysicalDeviceFormatProperties2(vk_physical_device_to_handle(cmd->vk.base.device->physical),
                                         image->vk.format, &props);
   /* Radish reports optimal-tiling features for its supported DRM modifier. */
   return image->vk.tiling == VK_IMAGE_TILING_LINEAR ? props.formatProperties.linearTilingFeatures :
                                                       props.formatProperties.optimalTilingFeatures;
}

void
rd_offsets(int32_t out[2][3], const VkOffset3D in[2])
{
   for (unsigned i = 0; i < 2; i++) {
      out[i][0] = in[i].x;
      out[i][1] = in[i].y;
      out[i][2] = in[i].z;
   }
}

bool
rd_clear_ds_range_valid(const struct vk_image *image, const VkImageSubresourceRange *range)
{
   const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   if (!range->aspectMask || (range->aspectMask & ~ds) ||
       (range->aspectMask & ~image->aspects) ||
       !(vk_image_usage(image, range->aspectMask) & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
       range->baseMipLevel >= image->mip_levels || range->baseArrayLayer >= image->array_layers)
      return false;

   uint32_t levels = vk_image_subresource_level_count(image, range);
   uint32_t layers = vk_image_subresource_layer_count(image, range);
   return levels && levels <= image->mip_levels - range->baseMipLevel &&
          layers && layers <= image->array_layers - range->baseArrayLayer;
}

