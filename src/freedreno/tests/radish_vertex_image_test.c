/* SPDX-License-Identifier: MIT */
#include "compiler/nir/nir_builder.h"
#include "radish/rd_nir_resources.h"

static const struct rd_nir_resource_binding binding = {
   .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .image_slot = 0,
   .texture_slot = UINT32_MAX, .sampler_slot = UINT32_MAX,
   .buffer_slot = UINT32_MAX, .plane_count = 1,
};

static const struct rd_nir_resource_binding *
resolve(void *data, uint32_t set, uint32_t slot, uint32_t element)
{
   (void)data;
   return set == 0 && slot == 0 && element == 0 ? &binding : NULL;
}

static void
check(unsigned access, bool store, bool atomic, enum glsl_sampler_dim dim, bool array)
{
   const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "vertex image");
   nir_variable *var = nir_variable_create(b.shader, nir_var_image,
      glsl_image_type(dim, array, GLSL_TYPE_UINT), "image");
   var->data.image.format = PIPE_FORMAT_R32_UINT;
   nir_def *deref = &nir_build_deref_var(&b, var)->def;
   nir_def *coord = nir_imm_ivec4(&b, 0, 0, 0, 0), *sample = nir_imm_int(&b, 0);
   nir_def *value = nir_image_deref_load(&b, 4, 32, deref, coord, sample,
      nir_imm_int(&b, 0), .image_dim = dim, .image_array = array,
      .format = PIPE_FORMAT_R32_UINT, .dest_type = nir_type_uint32, .access = access);
   if (store)
      nir_image_deref_store(&b, deref, coord, sample, value, nir_imm_int(&b, 0),
         .image_dim = dim, .image_array = array, .format = PIPE_FORMAT_R32_UINT,
         .src_type = nir_type_uint32);
   if (atomic)
      nir_image_deref_atomic(&b, 32, deref, coord, sample, nir_imm_int(&b, 1),
         .image_dim = dim, .image_array = array, .format = PIPE_FORMAT_R32_UINT,
         .atomic_op = nir_atomic_op_iadd);
   struct rd_nir_resource_usage usage;
   assert(rd_nir_lower_compute_resources(b.shader, resolve, NULL, &usage));
   assert(usage.image_count == 1 && usage.images == 1);
   bool atomic_load = access & ACCESS_ATOMIC;
   assert(usage.image_writes == (unsigned)(store || atomic || atomic_load));
   assert(usage.image_unsupported_vertex ==
          (unsigned)(dim != GLSL_SAMPLER_DIM_2D || array ||
                     !!(access & (ACCESS_COHERENT | ACCESS_VOLATILE | ACCESS_ATOMIC))));
   if (!store && !atomic && !atomic_load) {
      nir_foreach_function_impl(impl, b.shader) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (intr->intrinsic == nir_intrinsic_image_load) {
                  assert(nir_intrinsic_access(intr) & ACCESS_CAN_REORDER);
                  assert(nir_intrinsic_format(intr) == PIPE_FORMAT_R32_UINT);
               }
            }
         }
      }
   }
   ralloc_free(b.shader);
}

static void
check_size(enum glsl_sampler_dim dim, bool array)
{
   const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "vertex image size");
   nir_variable *var = nir_variable_create(b.shader, nir_var_image,
      glsl_image_type(dim, array, GLSL_TYPE_UINT), "image");
   var->data.image.format = PIPE_FORMAT_R32_UINT;
   nir_def *deref = &nir_build_deref_var(&b, var)->def;
   nir_image_deref_size(&b, 4, 32, deref, nir_imm_int(&b, 0),
      .image_dim = dim, .image_array = array,
      .format = PIPE_FORMAT_R32_UINT, .access = 0);
   struct rd_nir_resource_usage usage;
   assert(rd_nir_lower_compute_resources(b.shader, resolve, NULL, &usage));
   assert(usage.image_count == 1 && usage.images == 1);
   assert(usage.image_writes == 0);
   assert(usage.image_unsupported_vertex == (unsigned)(dim != GLSL_SAMPLER_DIM_2D || array));
   ralloc_free(b.shader);
}

int main(void)
{
   glsl_type_singleton_init_or_ref();
   check(0, false, false, GLSL_SAMPLER_DIM_2D, false);
   check(ACCESS_NON_WRITEABLE, false, false, GLSL_SAMPLER_DIM_2D, false);
   check(0, true, false, GLSL_SAMPLER_DIM_2D, false);
   check(0, false, true, GLSL_SAMPLER_DIM_2D, false);
   check(ACCESS_COHERENT, false, false, GLSL_SAMPLER_DIM_2D, false);
   check(ACCESS_VOLATILE, false, false, GLSL_SAMPLER_DIM_2D, false);
   check(ACCESS_ATOMIC, false, false, GLSL_SAMPLER_DIM_2D, false);
   check(0, false, false, GLSL_SAMPLER_DIM_2D, true);
   check(0, false, false, GLSL_SAMPLER_DIM_3D, false);
   check_size(GLSL_SAMPLER_DIM_2D, false);
   check_size(GLSL_SAMPLER_DIM_2D, true);
   check_size(GLSL_SAMPLER_DIM_3D, false);
   glsl_type_singleton_decref();
   return 0;
}
