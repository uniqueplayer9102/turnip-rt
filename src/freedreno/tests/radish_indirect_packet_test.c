#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "fd5_hw.h"

#define IR3_CONST_ALLOC_DRIVER_PARAMS 0
struct fd_bo { uint8_t *data; unsigned size; };
struct rd_memory { struct fd_bo *bo; };
struct rd_buffer { struct { VkDeviceSize size; } vk; struct rd_memory *memory; VkDeviceSize offset; };
struct ir3_const_state {
   struct { struct { unsigned offset_vec4; } consts[1]; } allocs;
   unsigned num_driver_params;
};
struct ir3_shader_variant {
   uint32_t local_size[3], shared_size, loops, instrlen, constlen;
   bool has_barrier, need_driver_params;
   struct { bool double_threadsize; } info;
   struct ir3_const_state state;
};
struct rd_pipeline { struct ir3_shader_variant *variant; bool packed_1d_barrier; };
struct rd_dispatch { struct rd_pipeline *pipeline; struct rd_buffer *indirect; VkDeviceSize indirect_offset; };
struct rd_device { void *trace; };
static bool enabled = true, profile, window_ok = true;
static bool debug_get_option_native_indirect(void) { return enabled; }
static bool debug_get_bool_option(const char *name, bool fallback)
{ (void)name; (void)fallback; return profile; }
static bool rd_window_pipeline(struct rd_device *device, const struct rd_pipeline *p, bool indirect)
{ (void)device; return window_ok && p && p->variant && !indirect; }
static const struct ir3_const_state *ir3_const_state(const struct ir3_shader_variant *v) { return &v->state; }

struct packet { unsigned opcode, count, written; bool register_write; uint32_t words[32]; };
struct fd_ringbuffer { struct packet packets[32]; unsigned count, waits; };
static void packet(struct fd_ringbuffer *ring, unsigned opcode, unsigned count, bool reg)
{
   assert(ring->count < 32 && count <= 32);
   struct packet *p = &ring->packets[ring->count++];
   *p = (struct packet) { .opcode = opcode, .count = count, .register_write = reg };
}
static void word(struct fd_ringbuffer *ring, uint32_t value)
{
   struct packet *p = &ring->packets[ring->count - 1];
   assert(p->written < p->count);
   p->words[p->written++] = value;
}
static void reloc(struct fd_ringbuffer *ring, struct fd_bo *bo, uint64_t offset, uint32_t flags, unsigned shift)
{
   assert(!shift && offset < bo->size);
   uint64_t address = (uintptr_t)(bo->data + offset);
   word(ring, (uint32_t)address | flags);
   word(ring, address >> 32);
}
#define OUT_PKT7(r, op, n) packet(r, op, n, false)
#define OUT_PKT4(r, op, n) packet(r, op, n, true)
#define OUT_RING(r, v) word(r, v)
#define OUT_RELOC(r, bo, off, flags, shift) reloc(r, bo, off, flags, shift)
#define OUT_WFI5(r) ((r)->waits++)
#include "indirect_under_test.h"

static uintptr_t address(const uint32_t *words)
{ return (uintptr_t)((uint64_t)words[0] | (uint64_t)words[1] << 32); }

static void test_eligibility(void)
{
   struct rd_device device = {0};
   struct ir3_shader_variant v = { .local_size = {2, 3, 2}, .instrlen = 8, .constlen = 32,
      .need_driver_params = true, .state = { .allocs.consts[0].offset_vec4 = 16, .num_driver_params = 12 } };
   struct rd_pipeline pipeline = { .variant = &v };
   uint8_t bytes[128];
   struct fd_bo bo = { bytes, sizeof(bytes) };
   struct rd_memory memory = { &bo };
   struct rd_buffer buffer = { .vk.size = 64, .memory = &memory, .offset = 16 };
   assert(rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 56));
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 51));
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, UINT64_MAX));
   buffer.offset = UINT32_MAX - 4;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 4));
   buffer.offset = 16;
   enabled = false; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); enabled = true;
   profile = true; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); profile = false;
   device.trace = &bo; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); device.trace = NULL;
   window_ok = false; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); window_ok = true;
   v.has_barrier = true; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); v.has_barrier = false;
   v.shared_size = 4; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); v.shared_size = 0;
   v.loops = 1; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); v.loops = 0;
   v.instrlen = 33; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); v.instrlen = 32;
   v.info.double_threadsize = true; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); v.info.double_threadsize = false;
   pipeline.packed_1d_barrier = true; assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52)); pipeline.packed_1d_barrier = false;
   v.state.allocs.consts[0].offset_vec4 = 17;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   v.state.allocs.consts[0].offset_vec4 = 32;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   v.state.allocs.consts[0].offset_vec4 = 16;
   v.state.num_driver_params = 21;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   v.state.num_driver_params = 0;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   v.need_driver_params = false;
   assert(rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
   buffer.memory = NULL;
   assert(!rd_native_indirect_supported(&device, &pipeline, &buffer, 52));
}

static void test_packets(const uint32_t grid[3])
{
   struct ir3_shader_variant v = { .local_size = {2, 3, 2}, .state = {
      .allocs.consts[0].offset_vec4 = 16, .num_driver_params = 12 } };
   struct rd_pipeline pipeline = { .variant = &v };
   _Alignas(16) uint8_t arguments[80], params[96];
   memset(arguments, 0xcd, sizeof(arguments));
   memset(params, 0xab, sizeof(params));
   memcpy(arguments + 68, grid, 12);
   uint8_t original[sizeof(arguments)]; memcpy(original, arguments, sizeof(original));
   struct fd_bo argument_bo = { arguments, sizeof(arguments) }, params_bo = { params, 80 };
   struct rd_memory memory = { &argument_bo };
   struct rd_buffer buffer = { .vk.size = 64, .memory = &memory, .offset = 16 };
   struct rd_dispatch dispatch = { &pipeline, &buffer, 52 };
   struct fd_ringbuffer ring = {0};
   rd_emit_indirect_driver_params(&ring, &dispatch, &params_bo);
   rd_emit_indirect_dispatch(&ring, &dispatch);
   uint32_t constants[16] = {0};
   unsigned copies = 0, executes = 0, loads = 0, memory_waits = 0;
   for (unsigned i = 0; i < ring.count; i++) {
      const struct packet *p = &ring.packets[i];
      assert(p->count == p->written);
      if (p->register_write) continue;
      if (p->opcode == CP_MEM_WRITE) {
         assert(address(p->words) == (uintptr_t)params);
         memcpy(params, p->words + 2, (p->count - 2) * 4);
      } else if (p->opcode == CP_MEM_TO_MEM) {
         uintptr_t src = address(p->words + 3), dst = address(p->words + 1);
         assert(src == (uintptr_t)arguments + 68 + copies * 4);
         assert(dst == (uintptr_t)params + copies * 4);
         assert(src + 4 <= (uintptr_t)arguments + sizeof(arguments));
         memcpy((void *)dst, (const void *)src, 4); copies++;
      } else if (p->opcode == CP_WAIT_MEM_WRITES) {
         memory_waits++;
      } else if (p->opcode == CP_LOAD_STATE4) {
         assert(copies == 3 && memory_waits == 2);
         assert(p->words[0] == (CP_LOAD_STATE4_0_DST_OFF(16) |
            CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) | CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
            CP_LOAD_STATE4_0_NUM_UNIT(4)));
         assert(address(p->words + 1) == ((uintptr_t)params | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS)));
         memcpy(constants, params, sizeof(constants)); loads++;
      } else if (p->opcode == CP_EXEC_CS_INDIRECT) {
         assert(p->count == 4 && p->words[0] == 0);
         assert(address(p->words + 1) == (uintptr_t)arguments + 68);
         assert(p->words[3] == (A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEX(1) |
            A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEY(2) | A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEZ(1)));
         executes++;
      } else assert(false);
   }
   assert(copies == 3 && loads == 1 && executes == 1 && ring.waits == 2);
   assert(memcmp(constants, grid, 12) == 0);
   assert(constants[3] == 3 && constants[4] == 0 && constants[5] == 0 && constants[6] == 0);
   assert(constants[7] == 16 && constants[8] == 2 && constants[9] == 3 && constants[10] == 2 && constants[11] == 4);
   for (unsigned i = 12; i < 16; i++) assert(constants[i] == 0);
   assert(memcmp(arguments, original, sizeof(arguments)) == 0);
   for (unsigned i = 80; i < sizeof(params); i++) assert(params[i] == 0xab);
}

int main(void)
{
   test_eligibility();
   const uint32_t grids[][3] = { {2, 3, 2}, {0, 3, 2}, {2, 0, 2}, {2, 3, 0}, {65535, 1, 1}, {1, 1, 1} };
   for (unsigned i = 0; i < sizeof(grids) / sizeof(grids[0]); i++) test_packets(grids[i]);
   puts("RADISH_INDIRECT_PACKETS PASS: eligibility, exact 12-byte arguments, offsets, padded parameters, 3D/zero/limit grids; host packet simulation only");
   return 0;
}
