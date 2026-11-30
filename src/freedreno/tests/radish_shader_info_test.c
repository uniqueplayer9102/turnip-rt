/* Shared translator coverage; no GPU execution or native printf claim. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "compiler/nir/nir.h"
#include "compiler/spirv/nir_spirv.h"
#include "compiler/spirv/spirv.h"

static uint32_t words[256];
static unsigned count;

static void emit(SpvOp op, unsigned operands, ...)
{
   words[count++] = ((operands + 1) << 16) | op;
   va_list args;
   va_start(args, operands);
   for (unsigned i = 0; i < operands; i++)
      words[count++] = va_arg(args, unsigned);
   va_end(args);
}

static void string(SpvOp op, unsigned id, const char *text)
{
   unsigned n = (strlen(text) + 4) / 4;
   words[count++] = ((1 + !!id + n) << 16) | op;
   if (id)
      words[count++] = id;
   memset(words + count, 0, n * 4);
   memcpy(words + count, text, strlen(text));
   count += n;
}

static void test_shader(bool expect)
{
   count = 5;
   words[0] = SpvMagicNumber;
   words[1] = 0x00010300; /* SPIR-V 1.3, Vulkan 1.1 */
   words[2] = 0;
   words[3] = 16;
   words[4] = 0;
   emit(SpvOpCapability, 1, SpvCapabilityShader);
   if (expect) {
      emit(SpvOpCapability, 1, SpvCapabilityExpectAssumeKHR);
      string(SpvOpExtension, 0, "SPV_KHR_expect_assume");
   } else {
      string(SpvOpExtension, 0, "SPV_KHR_non_semantic_info");
      string(SpvOpExtInstImport, 12, "NonSemantic.Radish.HostTest");
   }
   emit(SpvOpMemoryModel, 2, SpvAddressingModelLogical, SpvMemoryModelGLSL450);
   emit(SpvOpEntryPoint, 4, SpvExecutionModelGLCompute, 8u, 0x6e69616du, 0u);
   emit(SpvOpExecutionMode, 5, 8u, SpvExecutionModeLocalSize, 1u, 1u, 1u);
   emit(SpvOpTypeVoid, 1, 1u);
   emit(SpvOpTypeFunction, 2, 2u, 1u);
   emit(SpvOpTypeBool, 1, 3u);
   emit(SpvOpConstantTrue, 2, 3u, 4u);
   emit(SpvOpTypeInt, 3, 5u, 32u, 0u);
   emit(SpvOpConstant, 3, 5u, 6u, 7u);
   emit(SpvOpConstant, 3, 5u, 7u, 9u);
   emit(SpvOpTypePointer, 3, 13u, SpvStorageClassFunction, 5u);
   if (!expect)
      emit(SpvOpExtInst, 4, 1u, 15u, 12u, 77u); /* ignored in preamble */
   emit(SpvOpFunction, 4, 1u, 8u, SpvFunctionControlMaskNone, 2u);
   emit(SpvOpLabel, 1, 9u);
   emit(SpvOpVariable, 3, 13u, 14u, SpvStorageClassFunction);
   if (expect) {
      emit(SpvOpAssumeTrueKHR, 1, 4u);
      emit(SpvOpExpectKHR, 4, 5u, 10u, 6u, 7u);
      emit(SpvOpStore, 2, 14u, 10u);
   } else {
      emit(SpvOpExtInst, 4, 1u, 11u, 12u, 77u); /* ignored in function */
      emit(SpvOpStore, 2, 14u, 6u);
   }
   emit(SpvOpReturn, 0);
   emit(SpvOpFunctionEnd, 0);
   const struct spirv_to_nir_options options = {
      .environment = NIR_SPIRV_VULKAN,
      .skip_os_break_in_debug_build = true,
      .printf = false,
   };
   const nir_shader_compiler_options nir_options = {0};
   glsl_type_singleton_init_or_ref();
   nir_shader *nir = spirv_to_nir(words, count, NULL, MESA_SHADER_COMPUTE,
                                  "main", &options, &nir_options);
   assert(nir);
   nir_validate_shader(nir, "radish shared shader information test");
   unsigned stores = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
            assert(intrinsic->intrinsic != nir_intrinsic_printf);
            if (intrinsic->intrinsic == nir_intrinsic_store_deref) {
               assert(nir_src_is_const(intrinsic->src[1]));
               assert(nir_src_as_uint(intrinsic->src[1]) == 7);
               stores++;
            }
         }
      }
   }
   assert(stores == 1); /* Expect returns value, not expected value. */
   ralloc_free(nir);
   glsl_type_singleton_decref();
}

int main(void)
{
   test_shader(false);
   test_shader(true);
   return 0;
}
