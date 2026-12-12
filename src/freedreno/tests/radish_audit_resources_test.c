/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* Keep the test oracle active in the NDEBUG build too. */
#undef assert
#define assert(condition) ((condition) ? (void)0 : abort())
#define UAV_SSBO 0x80
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
enum a4xx_state_block { SB4_VS_TEX, SB4_FS_TEX };
enum { ST4_SHADER, REG_A5XX_TPL1_TP_BORDER_COLOR_BASE_ADDR };
struct rd_device { void *border_colors; unsigned border_colors_offset; };
struct fd_ringbuffer { unsigned emitted, slot, descriptor; };
struct rd_descriptor { uint32_t sampler[4], id; };
struct rd_resource { unsigned id; };
struct ir3_ibo_mapping { unsigned num_tex, tex_base; uint8_t tex_to_image[32]; };
struct ir3_shader_variant { struct ir3_ibo_mapping image_mapping; };
struct rd_nir_resource_usage { unsigned sampler_count, samplers, image_count, texture_count, textures, images; };
struct rd_pipeline {
   struct rd_nir_resource_usage resource_usage;
   unsigned sampler_descriptors[16], image_descriptors[16], buffer_descriptors[32];
   struct ir3_shader_variant *variant;
   unsigned buffer_count, descriptor_count, texture_descriptors[20], texture_planes[20];
};
#define OUT_PKT4(...) ((void)0)
#define OUT_RELOC(ring, bo, offset, a, b) ((void)(ring), (void)(bo), (void)(offset))
#define OUT_RING(...) ((void)0)
#define rd_sampler_descriptor(...) ((void)0)
#define rd_resource_packet(...) ((void)0)
#define rd_emit_sampled_textures(ring, sb, stage, descriptors, skip) \
   ((void)(ring), (void)(sb), (void)(stage), (void)(descriptors), (void)(skip))
static bool rd_make_resource(const struct rd_descriptor *d, struct rd_resource *r, unsigned plane)
{ assert(!plane); r->id = d->id; return d->id != 0; }
static void rd_emit_resource_texture_sb(struct fd_ringbuffer *ring, unsigned slot,
                                        const struct rd_resource *r, enum a4xx_state_block sb)
{ assert(sb == SB4_VS_TEX); ring->emitted++; ring->slot = slot; ring->descriptor = r->id; }
#include "audit_resources_under_test.h"
int main(void)
{
   struct rd_device device = {0};
   struct ir3_shader_variant variant = { .image_mapping = { .num_tex = 1, .tex_base = 16 } };
    struct rd_pipeline stage = { .variant = &variant, .buffer_count = 32,
                                .descriptor_count = 64, .resource_usage.image_count = 16 };
   struct rd_descriptor descriptors[64] = {0};
   for (unsigned i = 0; i < 64; i++) descriptors[i].id = i + 1;
   /* Exercise every legal SSBO index, including the last graphics buffer. */
   for (unsigned i = 0; i < 32; i++) {
      struct fd_ringbuffer ring = {0};
      stage.buffer_descriptors[i] = 63 - i;
       variant.image_mapping.tex_to_image[0] = UAV_SSBO | i;
       assert(rd_stage_resources_ready(&stage, &variant, descriptors));
      rd_emit_stage_textures(&device, &ring, SB4_VS_TEX, &stage, &variant, descriptors, UINT32_MAX);
      assert(ring.emitted == 1 && ring.slot == 16 && ring.descriptor == 64 - i);
   }
   for (unsigned i = 0; i < 16; i++) {
      struct fd_ringbuffer ring = {0};
      stage.image_descriptors[i] = 32 + i;
       variant.image_mapping.tex_to_image[0] = i;
       assert(rd_stage_resources_ready(&stage, &variant, descriptors));
      rd_emit_stage_textures(&device, &ring, SB4_VS_TEX, &stage, &variant, descriptors, UINT32_MAX);
      assert(ring.emitted == 1 && ring.descriptor == 33 + i);
   }
   /* Entry count alone is not enough: reject out-of-range and wrapping
    * texture-slot ranges before any packets are emitted. */
   variant.image_mapping.num_tex = 2;
   variant.image_mapping.tex_base = 31;
   variant.image_mapping.tex_to_image[0] = UAV_SSBO;
   variant.image_mapping.tex_to_image[1] = UAV_SSBO;
   assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
   variant.image_mapping.num_tex = 1;
   assert(rd_stage_resources_ready(&stage, &variant, descriptors));
   variant.image_mapping.tex_base = UINT32_MAX;
   assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
   variant.image_mapping.tex_base = 16;
    uint32_t slot;
    stage.buffer_count = 20;
    assert(!rd_mapping_descriptor(&stage, UAV_SSBO | 20, &slot));
    assert(!rd_mapping_descriptor(&stage, UAV_SSBO | 127, &slot));
    assert(!rd_mapping_descriptor(&stage, 16, &slot));
    variant.image_mapping.tex_to_image[0] = UAV_SSBO | 20;
    assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
    struct fd_ringbuffer ring = {0};
    rd_emit_stage_textures(&device, &ring, SB4_VS_TEX, &stage, &variant, descriptors, UINT32_MAX);
    assert(!ring.emitted);
    variant.image_mapping.tex_to_image[0] = UAV_SSBO;
    descriptors[stage.buffer_descriptors[0]].id = 0;
    assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
    variant.image_mapping.num_tex = 0;
    stage.resource_usage.texture_count = 1;
    stage.resource_usage.textures = 1;
    descriptors[0].id = 0;
    assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
    descriptors[0].id = 1;
    assert(rd_stage_resources_ready(&stage, &variant, descriptors));
    /* Binning preflight must use the selected variant, not stage.variant. */
    struct ir3_shader_variant binning = {0};
    variant.image_mapping.num_tex = 1;
    variant.image_mapping.tex_to_image[0] = UAV_SSBO | 127;
    assert(!rd_stage_resources_ready(&stage, &variant, descriptors));
    assert(rd_stage_resources_ready(&stage, &binning, descriptors));
    variant.image_mapping.num_tex = 0;
    binning.image_mapping.num_tex = 1;
    binning.image_mapping.tex_to_image[0] = UAV_SSBO | 127;
    assert(rd_stage_resources_ready(&stage, &variant, descriptors));
    assert(!rd_stage_resources_ready(&stage, &binning, descriptors));
    return 0;
}
