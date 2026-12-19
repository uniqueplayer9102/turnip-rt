#include "rd_private.h"
#include "util/log.h"
#include "util/u_atomic.h"
#include "vk_descriptor_update_template.h"
#include "vk_common_entrypoints.h"
#include "vk_format.h"

static bool
rd_descriptor_type_supported(VkDescriptorType type)
{
   switch (type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      return true;
   default:
      return false;
   }
}

static bool
rd_descriptor_layout_supported(const VkDescriptorSetLayoutCreateInfo *info,
                                uint32_t *binding_count, uint32_t *descriptor_count)
{
   if (!binding_count || !descriptor_count)
      return false;
   *binding_count = 0;
   *descriptor_count = 0;
   if (!info || (info->flags & ~VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) ||
       (info->bindingCount && !info->pBindings))
      return false;
   uint32_t active_bindings[RD_MAX_BINDINGS];
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      if (!binding->descriptorCount)
         continue;
      if ((info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) &&
          (binding->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
           binding->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
           binding->descriptorCount > 32 - *descriptor_count))
         return false;
      if (!rd_descriptor_type_supported(binding->descriptorType) ||
          binding->descriptorCount > RD_MAX_BINDINGS - *descriptor_count)
         return false;
      /* Immutable sampler copies look up the destination by binding number. */
      for (uint32_t j = 0; j < *binding_count; j++) {
         if (active_bindings[j] == binding->binding)
            return false;
      }
      if (binding->pImmutableSamplers &&
          (binding->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
           binding->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
         bool converted = false;
         for (uint32_t j = 0; j < binding->descriptorCount; j++) {
            VK_FROM_HANDLE(rd_sampler, sampler, binding->pImmutableSamplers[j]);
            if (!sampler || (binding->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER &&
                             sampler->state.has_ycbcr_conversion))
               return false;
            if (!j)
               converted = sampler->state.has_ycbcr_conversion;
            else if (converted != sampler->state.has_ycbcr_conversion)
               return false;
         }
      }
      *descriptor_count += binding->descriptorCount;
      active_bindings[(*binding_count)++] = binding->binding;
   }
   return true;
}

VKAPI_ATTR void VKAPI_CALL
rd_GetDescriptorSetLayoutSupport(VkDevice handle,
   const VkDescriptorSetLayoutCreateInfo *info, VkDescriptorSetLayoutSupport *support)
{
   if (!support)
      return;
   uint32_t bindings, descriptors;
   support->supported = rd_descriptor_layout_supported(info, &bindings, &descriptors);
   VkDescriptorSetVariableDescriptorCountLayoutSupport *variable =
      vk_find_struct(support->pNext, DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT);
   if (variable)
      variable->maxVariableDescriptorCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateDescriptorSetLayout(VkDevice handle,
   const VkDescriptorSetLayoutCreateInfo *info,
   const VkAllocationCallbacks *allocator, VkDescriptorSetLayout *out)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   if (!out)
      return VK_ERROR_INITIALIZATION_FAILED;
   *out = VK_NULL_HANDLE;
   if (!info)
      return VK_ERROR_INITIALIZATION_FAILED;
   uint32_t bindings, descriptors;
   if (!rd_descriptor_layout_supported(info, &bindings, &descriptors))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   uint32_t immutable_count = 0;
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      if (binding->pImmutableSamplers &&
          (binding->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
           binding->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER))
         immutable_count += binding->descriptorCount;
   }
   size_t size = sizeof(struct rd_set_layout) + bindings * sizeof(struct rd_binding) +
                 immutable_count * sizeof(struct vk_sampler_state);
   struct rd_set_layout *layout = vk_descriptor_set_layout_zalloc(&device->vk, size, info);
   if (!layout)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   layout->binding_count = bindings;
   layout->immutable_count = immutable_count;
   layout->immutable_sampler_states = (void *)&layout->bindings[bindings];
   layout->descriptor_count = descriptors;
   layout->pool_descriptor_count = descriptors;
   uint32_t slot = 0, index = 0;
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      if (!info->pBindings[i].descriptorCount)
         continue;
      layout->bindings[index++] = (struct rd_binding) {
         .binding = info->pBindings[i].binding,
         .count = info->pBindings[i].descriptorCount,
         .slot = slot,
         .type = info->pBindings[i].descriptorType,
         .stages = info->pBindings[i].stageFlags,
         .immutable_offset = info->pBindings[i].pImmutableSamplers &&
            (info->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
             info->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ? 0 : UINT32_MAX,
      };
      slot += info->pBindings[i].descriptorCount;
   }
   for (uint32_t i = 1; i < layout->binding_count; i++) {
      struct rd_binding binding = layout->bindings[i];
      uint32_t j = i;
      while (j && layout->bindings[j - 1].binding > binding.binding) {
         layout->bindings[j] = layout->bindings[j - 1];
         j--;
      }
      layout->bindings[j] = binding;
   }
   slot = 0;
   uint32_t immutable_offset = 0;
   for (uint32_t i = 0; i < layout->binding_count; i++) {
      if (layout->bindings[i].immutable_offset != UINT32_MAX) {
         layout->bindings[i].immutable_offset = immutable_offset;
         immutable_offset += layout->bindings[i].count;
      }
      layout->bindings[i].slot = slot;
      slot += layout->bindings[i].count;
      if (layout->bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
          layout->bindings[i].type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
         layout->vk.dynamic_descriptor_count += layout->bindings[i].count;
   }
   for (uint32_t i = 0; i < info->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *binding = &info->pBindings[i];
      if (!binding->descriptorCount || !binding->pImmutableSamplers ||
          (binding->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER &&
           binding->descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER))
         continue;
      for (uint32_t j = 0; j < layout->binding_count; j++) {
         if (layout->bindings[j].binding != binding->binding)
            continue;
         for (uint32_t k = 0; k < binding->descriptorCount; k++) {
            uint32_t offset = layout->bindings[j].immutable_offset + k;
            VK_FROM_HANDLE(rd_sampler, sampler, binding->pImmutableSamplers[k]);
            layout->immutable_sampler_states[offset] = sampler->state;
         }
      }
   }
   for (uint32_t i = 0; i < layout->binding_count; i++) {
      const struct rd_binding *binding = &layout->bindings[i];
      if (binding->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || binding->immutable_offset == UINT32_MAX)
         continue;
      uint32_t count = 1;
      for (uint32_t j = 0; j < binding->count; j++) {
         const struct vk_sampler_state *sampler = &layout->immutable_sampler_states[binding->immutable_offset + j];
         if (sampler->has_ycbcr_conversion)
            count = MAX2(count, vk_format_get_plane_count(sampler->ycbcr_conversion.format));
      }
      layout->pool_descriptor_count += (count - 1) * binding->count;
   }
   struct mesa_blake3 hash;
   _mesa_blake3_init(&hash);
   /* Keep ordinary layout hashes unchanged, including existing caches. */
   if (info->flags)
      _mesa_blake3_update(&hash, &info->flags, sizeof(info->flags));
   _mesa_blake3_update(&hash, &layout->binding_count, sizeof(layout->binding_count));
   _mesa_blake3_update(&hash, layout->bindings,
                       layout->binding_count * sizeof(struct rd_binding));
   _mesa_blake3_update(&hash, &layout->immutable_count, sizeof(layout->immutable_count));
   _mesa_blake3_update(&hash, layout->immutable_sampler_states,
                       layout->immutable_count * sizeof(struct vk_sampler_state));
   _mesa_blake3_final(&hash, layout->vk.blake3);
   *out = rd_set_layout_to_handle(layout);
   return VK_SUCCESS;
}

static const struct rd_binding *
rd_find_binding(struct rd_set_layout *layout, uint32_t binding)
{
   uint32_t first = 0, last = layout->binding_count;
   while (first < last) {
      uint32_t middle = first + (last - first) / 2;
      if (layout->bindings[middle].binding < binding)
         first = middle + 1;
      else
         last = middle;
   }
   return first < layout->binding_count && layout->bindings[first].binding == binding ?
      &layout->bindings[first] : NULL;
}

static bool
rd_descriptor_span_valid(const struct rd_set_layout *layout, uint32_t first,
                          VkDescriptorType type, uint32_t count)
{
   if (first > layout->descriptor_count || count > layout->descriptor_count - first)
      return false;
   /* Layout bindings have ascending, non-overlapping slots. Walk them once
    * instead of rescanning the whole layout for every descriptor element. */
   uint32_t index = 0;
   for (uint32_t slot = first; slot < first + count; slot++) {
      while (index < layout->binding_count) {
         const struct rd_binding *candidate = &layout->bindings[index];
         if (slot < candidate->slot || slot - candidate->slot < candidate->count)
            break;
         index++;
      }
      if (index == layout->binding_count)
         return false;
      const struct rd_binding *binding = &layout->bindings[index];
      if (slot < binding->slot || slot - binding->slot >= binding->count ||
          binding->type != type)
         return false;
   }
   return true;
}

static const struct vk_sampler_state *
rd_immutable_sampler(const struct rd_set_layout *layout, uint32_t slot)
{
   if (!layout->immutable_count)
      return NULL;
   /* Find the last binding whose first slot is at or before this slot. */
   uint32_t first = 0, last = layout->binding_count;
   while (first < last) {
      uint32_t middle = first + (last - first) / 2;
      if (layout->bindings[middle].slot <= slot)
         first = middle + 1;
      else
         last = middle;
   }
   if (!first)
      return NULL;
   const struct rd_binding *binding = &layout->bindings[first - 1];
   if (slot - binding->slot >= binding->count || binding->immutable_offset == UINT32_MAX)
      return NULL;
   return &layout->immutable_sampler_states[binding->immutable_offset + slot - binding->slot];
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateDescriptorPool(VkDevice handle, const VkDescriptorPoolCreateInfo *info,
                        const VkAllocationCallbacks *allocator, VkDescriptorPool *out)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   if (info->flags & ~VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   uint64_t count = 0;
   for (uint32_t i = 0; i < info->poolSizeCount; i++) {
      if (!rd_descriptor_type_supported(info->pPoolSizes[i].type))
         return VK_ERROR_FEATURE_NOT_PRESENT;
      count += info->pPoolSizes[i].descriptorCount;
   }
   if (count > UINT32_MAX)
      return VK_ERROR_OUT_OF_POOL_MEMORY;
   struct rd_descriptor_pool *pool = vk_object_zalloc(&device->vk, allocator,
      sizeof(*pool), VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (!pool)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   pool->alloc = allocator ? *allocator : device->vk.alloc;
   pool->max_sets = info->maxSets;
   pool->max_descriptors = count;
   list_inithead(&pool->sets);
   *out = rd_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

static void
rd_descriptor_set_init_version(struct rd_device *device, struct rd_descriptor_set *set)
{
   set->version = (struct rd_descriptor_set_version) {
      .serial = p_atomic_inc_return(&device->descriptor_set_serial),
   };
}

static void
rd_free_set(struct rd_device *device, struct rd_descriptor_set *set)
{
   list_del(&set->link);
   set->pool->used_sets--;
   set->pool->used_descriptors -= set->layout->pool_descriptor_count;
   vk_descriptor_set_layout_unref(&device->vk, &set->layout->vk);
   vk_object_free(&device->vk, &set->pool->alloc, set);
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_ResetDescriptorPool(VkDevice handle, VkDescriptorPool pool_handle,
                       VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_descriptor_pool, pool, pool_handle);
   list_for_each_entry_safe(struct rd_descriptor_set, set, &pool->sets, link)
      rd_free_set(device, set);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
rd_DestroyDescriptorPool(VkDevice handle, VkDescriptorPool pool_handle,
                         const VkAllocationCallbacks *allocator)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_descriptor_pool, pool, pool_handle);
   if (!pool)
      return;
   rd_ResetDescriptorPool(handle, pool_handle, 0);
   vk_object_free(&device->vk, allocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_AllocateDescriptorSets(VkDevice handle, const VkDescriptorSetAllocateInfo *info,
                          VkDescriptorSet *out)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_descriptor_pool, pool, info->descriptorPool);
   memset(out, 0, info->descriptorSetCount * sizeof(*out));
   uint64_t descriptors = 0;
   for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
      VK_FROM_HANDLE(rd_set_layout, layout, info->pSetLayouts[i]);
      if (layout->vk.flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      descriptors += layout->pool_descriptor_count;
   }
   if (info->descriptorSetCount > pool->max_sets - pool->used_sets ||
       descriptors > pool->max_descriptors - pool->used_descriptors)
      return VK_ERROR_OUT_OF_POOL_MEMORY;
   for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
      VK_FROM_HANDLE(rd_set_layout, layout, info->pSetLayouts[i]);
      struct rd_descriptor_set *set = vk_object_zalloc(&device->vk, &pool->alloc,
         sizeof(*set) + layout->descriptor_count * sizeof(struct rd_descriptor), VK_OBJECT_TYPE_DESCRIPTOR_SET);
      if (!set) {
         for (uint32_t j = 0; j < i; j++) {
            rd_free_set(device, rd_descriptor_set_from_handle(out[j]));
            out[j] = VK_NULL_HANDLE;
         }
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      vk_descriptor_set_layout_ref(&layout->vk);
      set->layout = layout;
      for (uint32_t j = 0; j < layout->binding_count; j++) {
         const struct rd_binding *binding = &layout->bindings[j];
         for (uint32_t k = 0; k < binding->count; k++) {
            uint32_t slot = binding->slot + k;
            set->descriptors[slot].type = binding->type;
            const struct vk_sampler_state *immutable = rd_immutable_sampler(layout, slot);
            if (immutable) {
               set->descriptors[slot].has_sampler = true;
               rd_sampler_descriptor(immutable, set->descriptors[slot].sampler);
            }
         }
      }
      set->pool = pool;
      pool->used_sets++;
      pool->used_descriptors += layout->pool_descriptor_count;
      list_addtail(&set->link, &pool->sets);
      rd_descriptor_set_init_version(device, set);
      out[i] = rd_descriptor_set_to_handle(set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_FreeDescriptorSets(VkDevice handle, VkDescriptorPool pool, uint32_t count,
                      const VkDescriptorSet *sets)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   for (uint32_t i = 0; i < count; i++)
      if (sets[i])
         rd_free_set(device, rd_descriptor_set_from_handle(sets[i]));
   return VK_SUCCESS;
}

static const struct vk_ycbcr_conversion_state *
rd_sampler_ycbcr_conversion(const struct vk_sampler_state *sampler)
{
   return sampler && sampler->has_ycbcr_conversion ? &sampler->ycbcr_conversion : NULL;
}

static bool
rd_ycbcr_conversions_match(const struct vk_ycbcr_conversion_state *a,
                           const struct vk_ycbcr_conversion_state *b)
{
   /* vk_ycbcr_conversion_state is initialized for bytewise comparison. */
   return a && b ? !memcmp(a, b, sizeof(*a)) : a == b;
}

static void
rd_validate_descriptor_conversion(struct rd_descriptor *descriptor,
                                  const struct vk_ycbcr_conversion_state *view_conversion,
                                  const struct vk_sampler_state *sampler, bool immutable)
{
   const struct vk_ycbcr_conversion_state *sampler_conversion = rd_sampler_ycbcr_conversion(sampler);
   if (!view_conversion && !sampler_conversion)
      return;

   /* For descriptor sets, the conversion must be fixed at pipeline creation
    * (VUID-VkWriteDescriptorSet-descriptorType-02738). */
   bool combined = descriptor->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   const char *reason;
   if (combined && !rd_ycbcr_conversions_match(view_conversion, sampler_conversion))
      reason = "image view and sampler YCbCr conversions do not match";
   else if (!immutable || !combined)
      reason = "YCbCr conversion requires an immutable sampler in a combined image sampler binding";
   else
      return;

   mesa_loge("radish: rejected descriptor: %s", reason);
   descriptor->image_view = NULL;
   descriptor->has_sampler = false;
}

static bool
rd_write_descriptor(struct rd_descriptor_set *set, uint32_t slot,
                    VkDescriptorType type, const void *data)
{
   const struct vk_sampler_state *immutable = rd_immutable_sampler(set->layout, slot);
   if (type == VK_DESCRIPTOR_TYPE_SAMPLER && immutable)
      return false;
   if (!data)
      return false;
   struct rd_descriptor descriptor = { .type = type };
   const struct vk_sampler_state *sampler_state = immutable;
   switch (type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
      VkDescriptorBufferInfo info;
      memcpy(&info, data, sizeof(info));
      descriptor.buffer = rd_buffer_from_handle(info.buffer);
      descriptor.offset = info.offset;
      descriptor.range = descriptor.buffer && info.offset <= descriptor.buffer->vk.size ?
         vk_buffer_range(&descriptor.buffer->vk, info.offset, info.range) : 0;
      break;
   }
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
      VkBufferView view;
      memcpy(&view, data, sizeof(view));
      descriptor.buffer_view = rd_buffer_view_from_handle(view);
      break;
   }
   default: {
      VkDescriptorImageInfo info;
      memcpy(&info, data, sizeof(info));
      descriptor.image_layout = info.imageLayout;
      if (type != VK_DESCRIPTOR_TYPE_SAMPLER)
         descriptor.image_view = rd_image_view_from_handle(info.imageView);
      if (type == VK_DESCRIPTOR_TYPE_SAMPLER ||
          type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
         if (!immutable) {
            VK_FROM_HANDLE(rd_sampler, sampler, info.sampler);
            if (sampler)
               sampler_state = &sampler->state;
         }
         if (sampler_state) {
            descriptor.has_sampler = true;
            rd_sampler_descriptor(sampler_state, descriptor.sampler);
         }
      }
      break;
   }
   }
   const struct vk_ycbcr_conversion_state *view_conversion =
      descriptor.image_view && descriptor.image_view->ycbcr ? &descriptor.image_view->conversion : NULL;
   rd_validate_descriptor_conversion(&descriptor, view_conversion, sampler_state, immutable != NULL);
   set->descriptors[slot] = descriptor;
   return true;
}

VKAPI_ATTR void VKAPI_CALL
rd_UpdateDescriptorSets(UNUSED VkDevice handle, uint32_t write_count,
                         const VkWriteDescriptorSet *writes,
                         uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
   if ((write_count && !writes) || (copy_count && !copies))
      return;
   for (uint32_t i = 0; i < write_count; i++) {
      VK_FROM_HANDLE(rd_descriptor_set, set, writes[i].dstSet);
      if (!set)
         continue;
      const struct rd_binding *binding = rd_find_binding(set->layout, writes[i].dstBinding);
      if (!binding || writes[i].descriptorType != binding->type ||
          writes[i].dstArrayElement > set->layout->descriptor_count - binding->slot ||
          !rd_descriptor_span_valid(set->layout, binding->slot + writes[i].dstArrayElement,
                                    writes[i].descriptorType, writes[i].descriptorCount))
         continue;
      bool written = false;
      for (uint32_t j = 0; j < writes[i].descriptorCount; j++) {
         const void *data;
         if (binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
             binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
             binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
             binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            data = writes[i].pBufferInfo ? &writes[i].pBufferInfo[j] : NULL;
         else if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                  binding->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
            data = writes[i].pTexelBufferView ? &writes[i].pTexelBufferView[j] : NULL;
         else
            data = writes[i].pImageInfo ? &writes[i].pImageInfo[j] : NULL;
         written |= rd_write_descriptor(set, binding->slot + writes[i].dstArrayElement + j,
                                        binding->type, data);
      }
      if (written)
         set->version.generation++;
   }
   for (uint32_t i = 0; i < copy_count; i++) {
      VK_FROM_HANDLE(rd_descriptor_set, src, copies[i].srcSet);
      VK_FROM_HANDLE(rd_descriptor_set, dst, copies[i].dstSet);
      if (!src || !dst || !copies[i].descriptorCount)
         continue;
      const struct rd_binding *sb = rd_find_binding(src->layout, copies[i].srcBinding);
      const struct rd_binding *db = rd_find_binding(dst->layout, copies[i].dstBinding);
      if (!sb || !db || sb->type != db->type ||
          copies[i].srcArrayElement > src->layout->descriptor_count - sb->slot ||
          copies[i].dstArrayElement > dst->layout->descriptor_count - db->slot ||
          !rd_descriptor_span_valid(src->layout, sb->slot + copies[i].srcArrayElement,
                                    sb->type, copies[i].descriptorCount) ||
          !rd_descriptor_span_valid(dst->layout, db->slot + copies[i].dstArrayElement,
                                    db->type, copies[i].descriptorCount))
         continue;
      uint32_t first = db->slot + copies[i].dstArrayElement;
      uint32_t src_first = sb->slot + copies[i].srcArrayElement;
      memmove(&dst->descriptors[first], &src->descriptors[src_first],
              copies[i].descriptorCount * sizeof(struct rd_descriptor));
      for (uint32_t j = 0; j < copies[i].descriptorCount; j++) {
         uint32_t slot = first + j;
         struct rd_descriptor *descriptor = &dst->descriptors[slot];
         const struct vk_sampler_state *immutable = rd_immutable_sampler(dst->layout, slot);
         if (immutable) {
            descriptor->has_sampler = true;
            rd_sampler_descriptor(immutable, descriptor->sampler);
         }
         if (descriptor->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && descriptor->image_view) {
            /* A copy may reference a destroyed view. Its conversion was
             * checked on write, so use the source layout, not the view. */
            const struct vk_sampler_state *source_sampler = rd_immutable_sampler(src->layout, src_first + j);
            rd_validate_descriptor_conversion(descriptor, rd_sampler_ycbcr_conversion(source_sampler),
                                              immutable, immutable != NULL);
         }
      }
      dst->version.generation++;
   }
}

static bool
rd_descriptor_template_data_valid(const struct vk_descriptor_template_entry *entry,
                                  uintptr_t address)
{
   if (!entry->array_count)
      return false;

   size_t element_size;
   switch (entry->type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      element_size = sizeof(VkDescriptorBufferInfo);
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      element_size = sizeof(VkBufferView);
      break;
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      element_size = sizeof(VkDescriptorImageInfo);
      break;
   default:
      return false;
   }

   /* pData has no size parameter; only check that the full byte span is
    * representable, including the bytes read by the last memcpy. */
   size_t last, end;
   return !__builtin_mul_overflow((size_t)(entry->array_count - 1), entry->stride, &last) &&
          !__builtin_add_overflow(entry->offset, last, &last) &&
          !__builtin_add_overflow(last, element_size, &end) &&
          end <= UINTPTR_MAX - address;
}

VKAPI_ATTR void VKAPI_CALL
rd_UpdateDescriptorSetWithTemplate(UNUSED VkDevice handle, VkDescriptorSet set_handle,
   VkDescriptorUpdateTemplate template_handle, const void *data)
{
   VK_FROM_HANDLE(rd_descriptor_set, set, set_handle);
   VK_FROM_HANDLE(vk_descriptor_update_template, update, template_handle);
   if (!set || !update || !data)
      return;
   bool written = false;
   for (uint32_t i = 0; i < update->entry_count; i++) {
      const struct vk_descriptor_template_entry *entry = &update->entries[i];
      const struct rd_binding *binding = rd_find_binding(set->layout, entry->binding);
      if (!binding || entry->type != binding->type ||
          entry->array_element > set->layout->descriptor_count - binding->slot ||
          !rd_descriptor_span_valid(set->layout, binding->slot + entry->array_element,
                                    entry->type, entry->array_count) ||
          !rd_descriptor_template_data_valid(entry, (uintptr_t)data))
         continue;
      for (uint32_t j = 0; j < entry->array_count; j++) {
         size_t offset = entry->offset + j * entry->stride;
         written |= rd_write_descriptor(set, binding->slot + entry->array_element + j,
                                        entry->type, (const uint8_t *)data + offset);
      }
   }
   if (written)
      set->version.generation++;
}

/* Copy-on-write banks also snapshot compute descriptors: dispatch records and
 * executed secondaries retain pointers, so published banks must never mutate.
 * The command buffer owns all versions until reset/destroy. */
VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateDescriptorUpdateTemplate(VkDevice handle, const VkDescriptorUpdateTemplateCreateInfo *info,
                                  const VkAllocationCallbacks *allocator, VkDescriptorUpdateTemplate *out)
{
   if (info->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR) {
      VK_FROM_HANDLE(vk_pipeline_layout, layout, info->pipelineLayout);
      if (!layout || info->set >= layout->set_count || info->set >= RD_MAX_SETS ||
          !(layout->set_layouts[info->set]->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR))
         return VK_ERROR_FEATURE_NOT_PRESENT;
   }
   VkResult result = vk_common_CreateDescriptorUpdateTemplate(handle, info, allocator, out);
   if (result == VK_SUCCESS && info->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR) {
      /* The common helper currently only stores set for ordinary templates. */
      VK_FROM_HANDLE(vk_descriptor_update_template, update, *out);
      update->set = info->set;
   }
   return result;
}

static struct rd_descriptor_set *
rd_push_descriptor_bank(struct rd_command_buffer *command, VkPipelineBindPoint point,
                        VkPipelineLayout layout_handle, uint32_t index)
{
   VK_FROM_HANDLE(vk_pipeline_layout, layout, layout_handle);
   if ((point != VK_PIPELINE_BIND_POINT_GRAPHICS && point != VK_PIPELINE_BIND_POINT_COMPUTE) ||
       !layout || index >= layout->set_count || index >= RD_MAX_SETS ||
       !(layout->set_layouts[index]->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return NULL;
   }
   struct rd_set_layout *set_layout = container_of(layout->set_layouts[index], struct rd_set_layout, vk);
   struct rd_device *device = container_of(command->vk.base.device, struct rd_device, vk);
   struct rd_descriptor_set *set = vk_object_zalloc(&device->vk, &command->vk.pool->alloc,
      sizeof(*set) + set_layout->descriptor_count * sizeof(struct rd_descriptor), VK_OBJECT_TYPE_DESCRIPTOR_SET);
   if (!set) {
      rd_set_error(&command->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   set->layout = set_layout;
   vk_descriptor_set_layout_ref(&set_layout->vk);
   rd_descriptor_set_init_version(device, set);
   const struct rd_bind_state *bound = &command->bind[point == VK_PIPELINE_BIND_POINT_GRAPHICS];
   const struct rd_descriptor_set *old = bound->sets[index];
   uint8_t compatibility[RD_MAX_SETS][BLAKE3_OUT_LEN];
   rd_layout_compatibility(layout, compatibility);
   if (old && (old->layout->vk.flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) &&
       !memcmp(old->layout->vk.blake3, set_layout->vk.blake3, BLAKE3_OUT_LEN) &&
       !memcmp(bound->set_compatibility[index][index], compatibility[index], BLAKE3_OUT_LEN))
      memcpy(set->descriptors, old->descriptors, set_layout->descriptor_count * sizeof(struct rd_descriptor));
   else {
      for (uint32_t i = 0; i < set_layout->binding_count; i++) {
         const struct rd_binding *binding = &set_layout->bindings[i];
         for (uint32_t j = 0; j < binding->count; j++)
            set->descriptors[binding->slot + j].type = binding->type;
      }
   }
   set->push_next = command->push_descriptor_sets;
   command->push_descriptor_sets = set;
   VkDescriptorSet handle = rd_descriptor_set_to_handle(set);
   rd_CmdBindDescriptorSets(rd_command_buffer_to_handle(command), point, layout_handle,
                            index, 1, &handle, 0, NULL);
   return set;
}

static void
rd_push_immutable_samplers(struct rd_descriptor_set *set, uint32_t binding_number,
                           uint32_t array_element, uint32_t count)
{
   const struct rd_binding *binding = rd_find_binding(set->layout, binding_number);
   if (!binding || binding->type != VK_DESCRIPTOR_TYPE_SAMPLER ||
       array_element > set->layout->descriptor_count - binding->slot ||
       !rd_descriptor_span_valid(set->layout, binding->slot + array_element, binding->type, count))
      return;
   for (uint32_t i = 0; i < count; i++) {
      uint32_t slot = binding->slot + array_element + i;
      const struct vk_sampler_state *sampler = rd_immutable_sampler(set->layout, slot);
      if (sampler) {
         set->descriptors[slot].has_sampler = true;
         rd_sampler_descriptor(sampler, set->descriptors[slot].sampler);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdPushDescriptorSetKHR(VkCommandBuffer handle, VkPipelineBindPoint point,
                           VkPipelineLayout layout, uint32_t index,
                           uint32_t write_count, const VkWriteDescriptorSet *writes)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!write_count || !writes) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_descriptor_set *set = rd_push_descriptor_bank(command, point, layout, index);
   if (!set)
      return;
   for (uint32_t i = 0; i < write_count; i++) {
      VkWriteDescriptorSet write = writes[i];
      write.dstSet = rd_descriptor_set_to_handle(set);
      rd_UpdateDescriptorSets(vk_device_to_handle(command->vk.base.device), 1, &write, 0, NULL);
      rd_push_immutable_samplers(set, write.dstBinding, write.dstArrayElement, write.descriptorCount);
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer handle, VkDescriptorUpdateTemplate template_handle,
                                       VkPipelineLayout layout, uint32_t index, const void *data)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   VK_FROM_HANDLE(vk_descriptor_update_template, update, template_handle);
   if (!update || !data || update->type != VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR ||
       update->set != index) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_descriptor_set *set = rd_push_descriptor_bank(command, update->bind_point, layout, index);
   if (!set)
      return;
   rd_UpdateDescriptorSetWithTemplate(vk_device_to_handle(command->vk.base.device),
      rd_descriptor_set_to_handle(set), template_handle, data);
   for (uint32_t i = 0; i < update->entry_count; i++) {
      const struct vk_descriptor_template_entry *entry = &update->entries[i];
      rd_push_immutable_samplers(set, entry->binding, entry->array_element, entry->array_count);
   }
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdPushDescriptorSet2(VkCommandBuffer handle, const VkPushDescriptorSetInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   uint32_t points = rd_bind_points_from_shader_stages(info->stageFlags);
   if (!points) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   if (points & RD_BIND_POINT_GRAPHICS_BIT)
      rd_CmdPushDescriptorSetKHR(handle, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout,
         info->set, info->descriptorWriteCount, info->pDescriptorWrites);
   if (points & RD_BIND_POINT_COMPUTE_BIT)
      rd_CmdPushDescriptorSetKHR(handle, VK_PIPELINE_BIND_POINT_COMPUTE, info->layout,
         info->set, info->descriptorWriteCount, info->pDescriptorWrites);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdPushDescriptorSetWithTemplate2(VkCommandBuffer handle,
   const VkPushDescriptorSetWithTemplateInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (!info) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   rd_CmdPushDescriptorSetWithTemplateKHR(handle, info->descriptorUpdateTemplate,
      info->layout, info->set, info->pData);
}

bool
rd_descriptor_dynamic_offset_valid(const struct rd_descriptor *descriptor, uint32_t offset)
{
   if (!descriptor->buffer || descriptor->offset > descriptor->buffer->vk.size)
      return false;
   VkDeviceSize remaining = descriptor->buffer->vk.size - descriptor->offset;
   return offset <= remaining && descriptor->range <= remaining - offset;
}

bool
rd_descriptor_apply_dynamic_offset(struct rd_descriptor *descriptor, uint32_t offset)
{
   if (!rd_descriptor_dynamic_offset_valid(descriptor, offset))
      return false;
   descriptor->offset += offset;
   return true;
}
