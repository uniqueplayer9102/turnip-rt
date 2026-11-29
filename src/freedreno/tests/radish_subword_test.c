/* SPDX-License-Identifier: MIT */
#include "compiler/nir/nir_builder.h"
#include "radish/rd_nir_resources.h"

/* Specialize descriptor sizes, then observe the memory operations left by
 * the real lowering passes. Binding 0 ends in a partial word; binding 1
 * collects the zero-extended load result. */
static bool
specialize_size(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_get_ssbo_size)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   unsigned size = nir_src_as_uint(intr->src[0]) == 0 ? *(unsigned *)data : 4;
   nir_def_replace(&intr->def, nir_imm_int(b, size));
   return true;
}

static void
fold(nir_shader *shader)
{
   bool progress;
   do {
      progress = nir_opt_constant_folding(shader);
      progress |= nir_opt_dead_cf(shader);
      progress |= nir_opt_remove_phis(shader);
      progress |= nir_opt_dce(shader);
   } while (progress);
}

static bool
check_access(unsigned bits, unsigned size, unsigned offset)
{
   const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "subword");
   unsigned bytes = bits / 8;
   nir_def *zero = nir_imm_int(&b, 0), *off = nir_imm_int(&b, offset);
   nir_def *value = nir_load_ssbo(&b, 1, bits, zero, off, .align_mul = bytes);
   nir_store_ssbo(&b, nir_u2u32(&b, value), nir_imm_int(&b, 1), zero,
                  .align_mul = 4, .write_mask = 1);
   nir_store_ssbo(&b, nir_imm_intN_t(&b, 0x5a, bits), zero, off,
                  .align_mul = bytes, .write_mask = 1);

   bool ok = rd_nir_lower_buffer_accesses(b.shader, true, true);
   nir_shader_intrinsics_pass(b.shader, specialize_size, nir_metadata_control_flow, &size);
   fold(b.shader);

   const uint32_t initial = 0x89abcdef;
   uint32_t word = initial, result = UINT32_MAX;
   unsigned loads = 0;
   nir_foreach_function_impl(impl, b.shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_store_ssbo) {
               ok &= nir_src_as_uint(intr->src[1]) == 1;
            } else if (intr->intrinsic == nir_intrinsic_load_ssbo ||
                       intr->intrinsic == nir_intrinsic_ssbo_atomic) {
               ok &= nir_src_as_uint(intr->src[0]) == 0 && intr->def.bit_size == 32 &&
                     nir_src_as_uint(intr->src[1]) == (offset & ~3u);
               if (intr->intrinsic == nir_intrinsic_load_ssbo) {
                  loads++;
                  b.cursor = nir_before_instr(instr);
                  nir_def_replace(&intr->def, nir_imm_int(&b, word));
               } else if (nir_intrinsic_atomic_op(intr) == nir_atomic_op_iand) {
                  word &= nir_src_as_uint(intr->src[2]);
               } else if (nir_intrinsic_atomic_op(intr) == nir_atomic_op_ior) {
                  word |= nir_src_as_uint(intr->src[2]);
               } else {
                  ok = false;
               }
            }
         }
      }
   }
   fold(b.shader);
   nir_foreach_function_impl(impl, b.shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (intr->intrinsic == nir_intrinsic_store_ssbo && nir_src_is_const(intr->src[0]))
                  result = nir_src_as_uint(intr->src[0]);
            }
         }
      }
   }
   unsigned shift = (offset % 4) * 8;
   uint32_t mask = BITFIELD_MASK(bits);
   bool valid = offset + bytes <= size;
   ok &= loads == (unsigned)valid && result == (valid ? (initial >> shift) & mask : 0) &&
         word == (valid ? (initial & ~(mask << shift)) | (0x5au << shift) : initial);
   if (!ok)
      fprintf(stderr, "%u-bit access, range %u, offset %u: loads=%u result=%#x word=%#x\n",
              bits, size, offset, loads, result, word);
   ralloc_free(b.shader);
   return ok;
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   bool ok = true;
   for (unsigned bits = 8; bits <= 16; bits *= 2)
      for (unsigned size = 1; size <= 8; size++)
         for (unsigned offset = 0; offset <= 8; offset += bits / 8)
            ok &= check_access(bits, size, offset);
   glsl_type_singleton_decref();
   return ok ? 0 : 1;
}
