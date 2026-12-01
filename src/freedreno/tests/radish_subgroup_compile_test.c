/* SPDX-License-Identifier: MIT */
/* Host-only backend coverage, not proof of A506 subgroup execution semantics. */
#include <assert.h>
#include "compiler/nir/nir_builder.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "ir3/ir3_nir.h"
#include "radish/rd_subgroup.h"

int main(void)
{
   glsl_type_singleton_init_or_ref();
   const struct fd_dev_id id = { .gpu_id = 506 };
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &id, fd_dev_info_raw(&id),
                                                     &(struct ir3_compiler_options){0});
   assert(compiler);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
       ir3_get_compiler_options(compiler), "radish subgroup size control compile");
   b.shader->info.workgroup_size[0] = 16;
   b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   nir_def *elected = nir_elect(&b, 1);
   nir_def *mask = nir_ballot(&b, 1, 32, elected);
   nir_barrier(&b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_SUBGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_ssbo);
   /* A side effect keeps ballot/elect live through optimization. */
   nir_store_ssbo(&b, mask, nir_imm_int(&b, 0),
                  nir_imul_imm(&b, nir_load_subgroup_invocation(&b), 4),
                  .write_mask = 1, .align_mul = 4);
   nir_validate_shader(b.shader, "before ir3 subgroup lowering");
   const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
      .requiredSubgroupSize = RD_SUBGROUP_SIZE,
   };
   const VkPipelineShaderStageCreateInfo stage = {
      .pNext = &required,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
   };
   assert(rd_subgroup_stage_valid(&stage, true, true));
   const uint32_t local_size[3] = {16, 1, 1};
   assert(rd_subgroup_workgroup_valid(stage.flags, local_size, 256));
   struct ir3_shader_options options = {
      .api_wavesize = IR3_SINGLE_ONLY, .real_wavesize = IR3_SINGLE_ONLY,
      .api_subgroup_size = RD_SUBGROUP_SIZE,
      .workgroup_resident_threads = compiler->info->threadsize_base,
      .max_compute_reg_footprint = 4096,
      .nir_options.a5xx_ssbo_size_consts = true,
   };
   ir3_finalize_nir(compiler, &options.nir_options, b.shader);
   struct ir3_shader *shader = ir3_shader_from_nir(compiler, b.shader, &options);
   assert(shader);
   struct ir3_shader_variant *variant = ir3_shader_create_variant(shader,
                                                     &(struct ir3_shader_key){0}, false);
   assert(variant && variant->bin);
   ir3_shader_destroy(shader);
   ralloc_free(variant);
   ir3_compiler_destroy(compiler);
   glsl_type_singleton_decref();
   return 0;
}
