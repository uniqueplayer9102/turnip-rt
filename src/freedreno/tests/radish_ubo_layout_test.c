/* SPDX-License-Identifier: MIT */
/* Real SPIR-V -> explicit NIR -> production UBO lowering. AI-generated. */
#include <stdio.h>
#include <stdlib.h>
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "radish/rd_nir_resources.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "ir3/ir3_nir.h"
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "failed: %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* Specialize the descriptor to the same slot/zero-offset pair as production;
 * actual descriptor and dynamic offsets are exercised by the GPU probe. */
static bool
descriptor(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_vulkan_descriptor)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_vec2(b, nir_imm_int(b, 0), nir_imm_int(b, 0)));
   return true;
}

static void
fold(nir_shader *nir)
{
   bool progress;
   do {
      progress = nir_opt_constant_folding(nir);
      progress |= nir_opt_algebraic(nir);
      progress |= nir_opt_dce(nir);
      progress |= nir_opt_dead_cf(nir);
   } while (progress);
}

static void
check_dynamic_load(const nir_shader_compiler_options *options)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "dynamic UBO byte offset");
   nir_def *offset = nir_imul_imm(&b, nir_channel(&b, nir_load_local_invocation_id(&b), 0), 4);
   nir_def *value = nir_load_ubo(&b, 2, 32, nir_imm_int(&b, 0), offset,
                               .align_mul = 8, .align_offset = 4,
                               .access = ACCESS_NON_WRITEABLE);
   nir_store_ssbo(&b, value, nir_imm_int(&b, 1), nir_imm_int(&b, 0),
                  .write_mask = 3, .align_mul = 4);
   nir_shader_intrinsics_pass(b.shader, rd_nir_lower_ubo_load, nir_metadata_control_flow, NULL);
   unsigned loads = 0;
   nir_foreach_function_impl(impl, b.shader) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
      if (instr->type != nir_instr_type_intrinsic) continue;
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      REQUIRE(intr->intrinsic != nir_intrinsic_load_ubo);
      if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
      REQUIRE(intr->src[1].ssa == offset && intr->num_components == 2 && intr->def.bit_size == 32);
      REQUIRE(nir_intrinsic_align_mul(intr) == 8 && nir_intrinsic_align_offset(intr) == 4);
      REQUIRE(nir_intrinsic_access(intr) == ACCESS_NON_WRITEABLE);
      loads++;
   }
   REQUIRE(loads == 1);
   nir_validate_shader(b.shader, "dynamic UBO lowering");
   ralloc_free(b.shader);
}

int
main(int argc, char **argv)
{
   REQUIRE(argc == 3);
   FILE *f = fopen(argv[1], "rb");
   REQUIRE(f && !fseek(f, 0, SEEK_END));
   long bytes = ftell(f);
   REQUIRE(bytes > 0 && !(bytes % 4));
   rewind(f);
   uint32_t *words = malloc(bytes);
   REQUIRE(words && fread(words, 1, bytes, f) == (size_t)bytes);
   fclose(f);
   glsl_type_singleton_init_or_ref();
   const struct fd_dev_id id = { .gpu_id = 506 };
   struct ir3_compiler *backend = ir3_compiler_create(NULL, &id, fd_dev_info_raw(&id),
                                                     &(struct ir3_compiler_options){0});
   REQUIRE(backend);
   const nir_shader_compiler_options *compiler = ir3_get_compiler_options(backend);
   check_dynamic_load(compiler);
   const struct spirv_to_nir_options options = {
      .environment = NIR_SPIRV_VULKAN,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .min_ubo_alignment = 16, .min_ssbo_alignment = 4,
   };
   nir_shader *nir = spirv_to_nir(words, bytes / 4, NULL, MESA_SHADER_COMPUTE,
                                 "main", &options, compiler);
   REQUIRE(nir);
   free(words);
   nir_lower_global_vars_to_local(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo | nir_var_mem_ubo,
                         nir_address_format_32bit_index_offset);
   nir_shader_intrinsics_pass(nir, descriptor, nir_metadata_control_flow, NULL);
   fold(nir);

   unsigned layout = atoi(argv[2]);
   bool compact = layout == 430, scalar = layout == 0;
   unsigned expected[36], n = 0;
   for (unsigned i = 0; i < 4; i++) expected[n++] = i * (compact ? 4 : 16);
   for (unsigned i = 0; i < 3; i++)
      for (unsigned j = 0; j < 2; j++) expected[n++] = (compact ? 16 : 64) + i * (compact ? 8 : 16) + j * 4;
   for (unsigned a = 0; a < 2; a++) {
      unsigned base = (compact ? 40 : 112) + a * (compact ? 24 : 64);
      for (unsigned i = 0; i < 2; i++) expected[n++] = base + i * (compact ? 4 : 16);
      for (unsigned i = 0; i < 2; i++)
         for (unsigned j = 0; j < 2; j++) expected[n++] = base + (compact ? 8 : 32) + i * (compact ? 8 : 16) + j * 4;
   }
   for (unsigned c = 0; c < 2; c++)
      for (unsigned r = 0; r < 2; r++) expected[n++] = (compact ? 88 : 240) + c * (compact ? 8 : 16) + r * 4;
   for (unsigned c = 0; c < 2; c++)
      for (unsigned r = 0; r < 2; r++) expected[n++] = (compact ? 104 : 272) + r * (compact ? 8 : 16) + c * 4;
   unsigned triples_base = scalar ? 120 : compact ? 128 : 304;
   unsigned triples_stride = scalar ? 12 : 16;
   for (unsigned i = 0; i < 2; i++)
      for (unsigned c = 0; c < 3; c++) expected[n++] = triples_base + i * triples_stride + c * 4;
   REQUIRE(n == 36);
   unsigned align[36] = {0}, align_offset[36] = {0};
   /* Inspect first, then mutate through the safe production pass. */
   for (unsigned pass = 0; pass < 2; pass++) {
      unsigned seen[36] = {0}, loads = 0;
      nir_foreach_function_impl(impl, nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_intrinsic) continue;
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (pass) REQUIRE(intr->intrinsic != nir_intrinsic_load_ubo);
               if (intr->intrinsic != (pass ? nir_intrinsic_load_ssbo : nir_intrinsic_load_ubo)) continue;
               REQUIRE(nir_src_is_const(intr->src[1]) && intr->num_components == 1 && intr->def.bit_size == 32);
               unsigned off = nir_src_as_uint(intr->src[1]), j;
               for (j = 0; j < 36 && expected[j] != off; j++);
               if (j == 36) {
                  fprintf(stderr, "unexpected UBO offset layout=%u pass=%u off=%u expected:",
                          layout, pass, off);
                  for (unsigned k = 0; k < 36; k++)
                     fprintf(stderr, " %u", expected[k]);
                  fputc('\n', stderr);
               }
               REQUIRE(j < 36);
               seen[j]++; loads++;
               if (!pass) {
                  align[j] = nir_intrinsic_align_mul(intr);
                  align_offset[j] = nir_intrinsic_align_offset(intr);
               } else {
                  REQUIRE(nir_intrinsic_align_mul(intr) == align[j]);
                  REQUIRE(nir_intrinsic_align_offset(intr) == align_offset[j]);
               }
            }
         }
      }
      REQUIRE(loads == 36);
      for (unsigned j = 0; j < 36; j++) REQUIRE(seen[j] == 1);
      if (!pass) nir_shader_intrinsics_pass(nir, rd_nir_lower_ubo_load, nir_metadata_control_flow, NULL);
   }
   nir_validate_shader(nir, "UBO layout production lowering");
   nir->info.num_ubos = 0;
   nir->info.num_ssbos = 1;
   struct ir3_shader_options backend_options = {
      .api_wavesize = IR3_SINGLE_ONLY, .real_wavesize = IR3_SINGLE_ONLY,
      .api_subgroup_size = 16,
      .workgroup_resident_threads = backend->info->threadsize_base,
      .max_compute_reg_footprint = 4096,
      .nir_options.a5xx_ssbo_size_consts = true,
   };
   ir3_finalize_nir(backend, &backend_options.nir_options, nir);
   struct ir3_shader *shader = ir3_shader_from_nir(backend, nir, &backend_options);
   REQUIRE(shader);
   struct ir3_shader_variant *variant = ir3_shader_create_variant(shader,
      &(struct ir3_shader_key){0}, false);
   REQUIRE(variant && variant->bin);
   ir3_shader_destroy(shader);
   ralloc_free(variant);
   ir3_compiler_destroy(backend);
   glsl_type_singleton_decref();
   printf("RADISH_UBO_LOWERING PASS layout=%s loads=36\n", argv[2]);
   return 0;
}
