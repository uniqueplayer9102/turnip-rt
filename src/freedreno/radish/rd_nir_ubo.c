/* SPDX-License-Identifier: MIT */
/* UBO byte offsets are already explicit; never re-pack them as std140. */
#include "compiler/nir/nir_builder.h"
#include "rd_nir_resources.h"

bool
rd_nir_lower_ubo_load(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_ubo)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *replacement = nir_load_ssbo(b, intr->num_components, intr->def.bit_size,
      intr->src[0].ssa, intr->src[1].ssa,
      .access = nir_intrinsic_access(intr),
      .align_mul = nir_intrinsic_align_mul(intr),
      .align_offset = nir_intrinsic_align_offset(intr));
   nir_def_replace(&intr->def, replacement);
   return true;
}
