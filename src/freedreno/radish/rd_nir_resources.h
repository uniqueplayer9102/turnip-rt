#ifndef RD_NIR_RESOURCES_H
#define RD_NIR_RESOURCES_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

struct nir_builder;
struct nir_intrinsic_instr;
bool rd_nir_lower_ubo_load(struct nir_builder *b, struct nir_intrinsic_instr *intr, void *data);

struct nir_shader;

struct rd_nir_resource_binding {
   uint32_t descriptor_set, binding, array_element, logical_slot, descriptor_slot;
   VkDescriptorType type;
   uint32_t buffer_slot, texture_slot, sampler_slot, image_slot;
   uint32_t plane_count;
};

struct rd_nir_resource_usage {
   uint64_t descriptors;
   uint32_t textures, samplers, images;
   uint32_t texture_count, sampler_count, image_count;
   uint32_t image_writes, image_unsupported_vertex;
};

typedef const struct rd_nir_resource_binding *(*rd_nir_resource_resolver)(
   void *data, uint32_t descriptor_set, uint32_t binding, uint32_t element);

bool rd_nir_lower_compute_resources(struct nir_shader *shader,
   rd_nir_resource_resolver resolve, void *data,
   struct rd_nir_resource_usage *usage);

bool rd_nir_lower_buffer_accesses(struct nir_shader *shader, bool robust, bool widen_subwords);

#endif
