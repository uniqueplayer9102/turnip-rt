/*
 * Copyright © 2016 Rob Clark <robclark@freedesktop.org>
 * SPDX-License-Identifier: MIT
 */

#include "rd_private.h"
#include "rd_trace.h"
#include "compiler/nir/nir_builder.h"
#include "ir3/ir3_nir.h"
#include "common/fd5_hw.h"
#include "common/freedreno_common.h"
#include "drm/freedreno_ringbuffer.h"
#include "drm/freedreno_ringbuffer_sp.h"
#include "vk_sync.h"
#include "vk_pipeline.h"
#include "drm-uapi/dma-buf.h"
#include "util/libsync.h"
#include "util/cache_ops.h"
#include "util/u_sync_provider.h"
#include "util/u_math.h"
#include "util/u_atomic.h"
#include "util/os_time.h"
#include "util/u_debug.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

DEBUG_GET_ONCE_NUM_OPTION(shared_groups, "RADISH_SHARED_GROUPS", 1)
DEBUG_GET_ONCE_NUM_OPTION(groups, "RADISH_GROUPS", 0)
DEBUG_GET_ONCE_NUM_OPTION(barrier_groups, "RADISH_BARRIER_GROUPS", 0)
DEBUG_GET_ONCE_NUM_OPTION(batch_chunks, "RADISH_BATCH_CHUNKS", 1)
DEBUG_GET_ONCE_NUM_OPTION(tiled_batch_chunks, "RADISH_TILED_BATCH_CHUNKS", 1)
DEBUG_GET_ONCE_NUM_OPTION(tiled_groups_x, "RADISH_TILED_GROUPS_X", 1)
DEBUG_GET_ONCE_BOOL_OPTION(window_wait_oldest, "RADISH_WINDOW_WAIT_OLDEST", true)
DEBUG_GET_ONCE_BOOL_OPTION(async_render_fence, "RADISH_ASYNC_RENDER_FENCE", true)
DEBUG_GET_ONCE_BOOL_OPTION(render_batch, "RADISH_RENDER_BATCH", false)
DEBUG_GET_ONCE_BOOL_OPTION(render_batch_debug, "RADISH_RENDER_BATCH_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(compute_tail_fence, "RADISH_COMPUTE_TAIL_FENCE", false)
DEBUG_GET_ONCE_BOOL_OPTION(native_indirect, "RADISH_NATIVE_INDIRECT", false)
DEBUG_GET_ONCE_BOOL_OPTION(native_indirect_debug, "RADISH_NATIVE_INDIRECT_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(submit_timing, "RADISH_SUBMIT_TIMING", false)
DEBUG_GET_ONCE_BOOL_OPTION(wait_timing, "RADISH_WAIT_TIMING", false)
DEBUG_GET_ONCE_BOOL_OPTION(fence_debug, "RADISH_FENCE_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(submit_diag, "RADISH_SUBMIT_DIAG", false)
DEBUG_GET_ONCE_NUM_OPTION(submit_diag_every, "RADISH_SUBMIT_DIAG_EVERY", 1)
DEBUG_GET_ONCE_BOOL_OPTION(a506_rb_dp2_workaround, "RADISH_A506_RB_DP2_WORKAROUND", true)
DEBUG_GET_ONCE_BOOL_OPTION(deferred_resource_diagnostics, "RADISH_RESOURCE_DIAGNOSTICS", false)
DEBUG_GET_ONCE_BOOL_OPTION(async_queue_sync_debug, "RADISH_ASYNC_QUEUE_SYNC_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(gpu_image_copy_debug, "RADISH_GPU_IMAGE_COPY_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(gpu_buffer_transfer_debug, "RADISH_GPU_BUFFER_TRANSFER_DEBUG", false)
DEBUG_GET_ONCE_BOOL_OPTION(gpu_buffer_transfer, "RADISH_GPU_BUFFER_TRANSFER", true)

static const char *rd_drain_names[RD_DRAIN_COUNT] = {
   "cpu", "final", "capacity", "signal", "fallback", "error", "trace",
   "capacity-reserve", "reap-error", "unsupported", "queue-idle",
   "signal-fallback", "other",
};

static unsigned
rd_drain_index(const char *reason)
{
   for (unsigned i = 0; i < RD_DRAIN_COUNT; i++)
      if (!strcmp(reason, rd_drain_names[i]))
         return i;
   return RD_DRAIN_OTHER;
}

static uint64_t
rd_submit_diag_accounted_ns(const struct rd_submit_diag *diag)
{
   return diag->submit_ready_ns + diag->completion_wait_ns + diag->oldest_wait_ns;
}

static void
rd_submit_diag_end_commands(struct rd_submit_diag *diag, uint64_t wall_ns,
                            uint64_t accounted_before)
{
   uint64_t accounted = rd_submit_diag_accounted_ns(diag) - accounted_before;
   diag->cmd_wall_ns = wall_ns;
   diag->cmd_host_ns = wall_ns - MIN2(wall_ns, accounted);
}

static void
rd_submit_diag_report(struct rd_device *device, const struct vk_queue_submit *submit,
                      bool async, VkResult result)
{
   struct rd_submit_diag *diag = &device->diag;
   int64_t every = debug_get_option_submit_diag_every();
   if (every > 0 && diag->id % (uint64_t)every == 0) {
      fprintf(stderr, "RADISH_SUBMIT_DIAG id=%" PRIu64 " seq=%" PRIu64 " async=%u"
              " waits=%u signals=%u marker=%u imported=%u cpu_signal=%u"
              " seq_before=%" PRIu64 " cmd_wall_ns=%" PRIu64 " cmd_host_ns=%" PRIu64
              " submit_ready_ns=%" PRIu64 " wait_export_ns=%" PRIu64
              " completion_wait_ns=%" PRIu64 " oldest_waits=%u oldest_wait_ns=%" PRIu64
              " wait_export_result=%d out_fence_export_failures=%u result=%d",
              diag->id, device->submit_count, async, submit->wait_count,
              submit->signal_count, diag->markers, diag->fence_imported, diag->cpu_signalled,
              diag->seq_before, diag->cmd_wall_ns, diag->cmd_host_ns,
              diag->submit_ready_ns, diag->wait_export_ns, diag->completion_wait_ns,
              diag->oldest_waits, diag->oldest_wait_ns, diag->wait_export_result,
              diag->out_fence_export_failures, result);
      for (unsigned i = 0; i < RD_DRAIN_COUNT; i++)
         if (diag->drain_count[i])
            fprintf(stderr, " %s=%u/%" PRIu64 "ns", rd_drain_names[i],
                    diag->drain_count[i], diag->drain_ns[i]);
      fprintf(stderr, "\n");
   }
   diag->id = 0;
}

struct rd_submit_profile {
   uint64_t chunks;
   int64_t total_ns;
   int64_t max_ns;
};

struct rd_gpu_elapsed {
   struct fd_bo *bo;
   void *map;
   const struct rd_dispatch *dispatch;
   const char *reason;
   const char *calibration;
   unsigned sample;
   uint64_t chunks;
   uint64_t submit_count;
};

static bool
rd_gpu_elapsed_reserve(unsigned *sample)
{
   static unsigned attempts;
   unsigned value = p_atomic_read(&attempts);
   while (value < 16) {
      unsigned observed = p_atomic_cmpxchg(&attempts, value, value + 1);
      if (observed == value) {
         *sample = value;
         return true;
      }
      value = observed;
   }
   return false;
}

static void
rd_gpu_elapsed_release(struct rd_gpu_elapsed *sample)
{
   if (sample && sample->bo) {
      fd_bo_del(sample->bo);
      sample->bo = NULL;
   }
}

static void
rd_gpu_elapsed_prepare(struct rd_device *device, struct rd_gpu_elapsed *sample)
{
   sample->bo = fd_bo_new(device->fd, 4096, 0, "radish-gpu-elapsed");
   if (!sample->bo)
      sample->reason = "bo_alloc";
   else if (fd_bo_cpu_prep(sample->bo, device->pipe,
                          FD_BO_PREP_WRITE | FD_BO_PREP_NOSYNC))
      sample->reason = "write_prep";
   else if (!(sample->map = fd_bo_map(sample->bo)))
      sample->reason = "map";
   if (sample->reason) {
      rd_gpu_elapsed_release(sample);
      return;
   }
   const uint64_t initial[4] = {
      UINT64_MAX, UINT64_C(0x1964a5a55a5acafe),
      UINT64_MAX, UINT64_C(0xe69b5a5aa5a53501)
   };
   memcpy(sample->map, initial, sizeof(initial));
   __sync_synchronize();
}

static void
rd_gpu_elapsed_emit(struct fd_ringbuffer *ring, struct fd_bo *bo,
                    unsigned offset)
{
   OUT_PKT7(ring, CP_EVENT_WRITE, 4);
   OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(RB_DONE_TS) |
                  CP_EVENT_WRITE_0_TIMESTAMP);
   OUT_RELOC(ring, bo, offset, 0, 0);
   OUT_RING(ring, 0);
}

static void
rd_gpu_elapsed_finish(struct rd_device *device, struct rd_gpu_elapsed *sample,
                      VkResult result, int64_t start, int64_t done)
{
   if (!sample)
      return;
   uint64_t values[4] = {UINT64_MAX, 0, UINT64_MAX, 0};
   uint64_t delta = 0, gpu_ns = 0;
   int64_t host_ns = start >= 0 && done > start ? done - start : 0;
   if (result != VK_SUCCESS)
      sample->reason = "submit_failed";
   else if (!sample->reason) {
      if (fd_bo_cpu_prep(sample->bo, device->pipe,
                         FD_BO_PREP_READ | FD_BO_PREP_NOSYNC)) {
         sample->reason = "read_prep";
      } else {
         __sync_synchronize();
         memcpy(values, sample->map, sizeof(values));
         if (values[1] != UINT64_C(0x1964a5a55a5acafe) ||
             values[3] != UINT64_C(0xe69b5a5aa5a53501))
            sample->reason = "guard";
         else if ((uint32_t)values[0] == UINT32_MAX ||
                  (uint32_t)(values[0] >> 32) == UINT32_MAX ||
                  (uint32_t)values[2] == UINT32_MAX ||
                  (uint32_t)(values[2] >> 32) == UINT32_MAX)
            sample->reason = "poison";
         else if (!values[0] || !values[2])
            sample->reason = "zero";
         else if (values[2] <= values[0])
            sample->reason = "order";
         else if (values[2] - values[0] > UINT64_C(96000000))
            sample->reason = "ticks";
         else if (!host_ns)
            sample->reason = "host_interval";
         else if (fd_ticks_to_ns(values[2] - values[0]) >
                  (uint64_t)host_ns + 1000)
            sample->reason = "interval";
         else {
            delta = values[2] - values[0];
            gpu_ns = fd_ticks_to_ns(delta);
         }
      }
   }
   char line[1024];
   int length = snprintf(line, sizeof(line),
      "RADISH_GPU_ELAPSED version=1 sample=%u valid=%u reason=%s pipeline=%p grid=4,2,1 local=16,8,1 instrlen=27 chunks=%" PRIu64 " submits=%" PRIu64 " submit_id=%" PRIu64 " start_ticks=%" PRIu64 " stop_ticks=%" PRIu64 " delta_ticks=%" PRIu64 " gpu_ns=%" PRIu64 " host_start_ns=%" PRId64 " host_done_ns=%" PRId64 " submit_ns=%" PRId64 " result=%d\n",
      sample->sample, (unsigned)(sample->reason == NULL), sample->reason ? sample->reason : "ok",
      (void *)sample->dispatch->pipeline, sample->chunks,
      device->submit_count - sample->submit_count, device->submit_count,
      values[0], values[2], delta, gpu_ns, start, done, host_ns, result);
   if (sample->calibration)
      length = snprintf(line, sizeof(line),
         "RADISH_GPU_ELAPSED version=1 sample=%u valid=%u reason=%s pipeline=%p grid=4,2,1 local=16,8,1 instrlen=%u chunks=%" PRIu64 " submits=%" PRIu64 " submit_id=%" PRIu64 " start_ticks=%" PRIu64 " stop_ticks=%" PRIu64 " delta_ticks=%" PRIu64 " gpu_ns=%" PRIu64 " host_start_ns=%" PRId64 " host_done_ns=%" PRId64 " submit_ns=%" PRId64 " result=%d calibration=%s\n",
         sample->sample, (unsigned)(sample->reason == NULL), sample->reason ? sample->reason : "ok",
         (void *)sample->dispatch->pipeline,
         sample->dispatch->pipeline->variant->instrlen, sample->chunks,
         device->submit_count - sample->submit_count, device->submit_count,
         values[0], values[2], delta, gpu_ns, start, done, host_ns, result,
         sample->calibration);
   if (length >= 0 && (size_t)length < sizeof(line))
      fputs(line, stderr);
   else
      fprintf(stderr, "RADISH_GPU_ELAPSED version=1 sample=%u valid=0 reason=report_overflow\n",
              sample->sample);
}

uint32_t
rd_rb_debug_eco_cntl(const struct rd_device *device)
{
   bool workaround = fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
      debug_get_option_a506_rb_dp2_workaround();
   return 0x00100000 | COND(workaround, 0x00000200);
}

static void
cs_restore_emit(struct fd_ringbuffer *ring, struct rd_device *device)
{
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BYPASS));
   OUT_RING(ring, 0x00000000); /* ADDR_LO */
   OUT_RING(ring, 0x00000000); /* ADDR_HI */
   OUT_RING(ring, 0x00000000);
   OUT_RING(ring, 0x00000000);

   OUT_PKT4(ring, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
   OUT_RING(ring, 0x00000000); /* UCHE_CACHE_INVALIDATE_MIN_LO */
   OUT_RING(ring, 0x00000000); /* UCHE_CACHE_INVALIDATE_MIN_HI */
   OUT_RING(ring, 0x00000000); /* UCHE_CACHE_INVALIDATE_MAX_LO */
   OUT_RING(ring, 0x00000000); /* UCHE_CACHE_INVALIDATE_MAX_HI */
   OUT_RING(ring, 0x00000012); /* UCHE_CACHE_INVALIDATE */

   OUT_WFI5(ring);

   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, 0x000fffff);

   OUT_PKT4(ring, REG_A5XX_RB_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000044);

   OUT_PKT4(ring, REG_A5XX_RB_DBG_ECO_CNTL, 1);
   OUT_RING(ring, rd_rb_debug_eco_cntl(device));

   OUT_PKT4(ring, REG_A5XX_PC_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001f);

   OUT_PKT4(ring, REG_A5XX_SP_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001e);

   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 540) {
      OUT_PKT4(ring, REG_A5XX_SP_DBG_ECO_CNTL, 1);
      OUT_RING(ring, 0x00000800);

      OUT_PKT4(ring, REG_A5XX_HLSQ_DBG_ECO_CNTL, 1);
      OUT_RING(ring, 0x00000000);
   } else {
      OUT_PKT4(ring, REG_A5XX_SP_DBG_ECO_CNTL, 1);
      OUT_RING(ring, 0x40000800);
   }

   OUT_PKT4(ring, REG_A5XX_TPL1_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000544);

   OUT_PKT4(ring, REG_A5XX_HLSQ_TIMEOUT_THRESHOLD_0, 2);
   OUT_RING(ring, 0x00000080); /* HLSQ_TIMEOUT_THRESHOLD_0 */
   OUT_RING(ring, 0x00000000); /* HLSQ_TIMEOUT_THRESHOLD_1 */

   OUT_PKT4(ring, REG_A5XX_VPC_DBG_ECO_CNTL, 1);
   OUT_RING(ring, 0x00000400);

   OUT_PKT4(ring, REG_A5XX_HLSQ_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000001);

   OUT_PKT4(ring, REG_A5XX_VPC_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000000);
}

static void
cs_program_emit(struct fd_ringbuffer *ring, struct rd_pipeline *pipeline)
{
   struct ir3_shader_variant *v = pipeline->variant;
   const struct ir3_info *i = &v->info;
   enum a3xx_threadsize thrsz = i->double_threadsize ? FOUR_QUADS : TWO_QUADS;

   /* if shader is more than 32*16 instructions, don't preload it.  Similar
    * to the combined restriction of 64*16 for VS+FS
    */
   unsigned instrlen = (v->instrlen > 32) ? 0 : v->instrlen;

   OUT_PKT4(ring, REG_A5XX_SP_SP_CNTL, 1);
   OUT_RING(ring, 0x00000000); /* SP_SP_CNTL */

   OUT_PKT4(ring, REG_A5XX_HLSQ_CONTROL_0_REG, 1);
   OUT_RING(ring, A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(TWO_QUADS) |
                     A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(thrsz) |
                     0x00000880 /* XXX */);

   OUT_PKT4(ring, REG_A5XX_SP_CS_CTRL_REG0, 1);
   OUT_RING(ring,
            A5XX_SP_CS_CTRL_REG0_THREADSIZE(thrsz) |
               A5XX_SP_CS_CTRL_REG0_HALFREGFOOTPRINT(i->max_half_reg + 1) |
               A5XX_SP_CS_CTRL_REG0_FULLREGFOOTPRINT(i->max_reg + 1) |
               A5XX_SP_CS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(v)) |
               COND(instrlen != 0, A5XX_SP_CS_CTRL_REG0_BUFFER) |
               0x2 /* XXX */);

   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONFIG, 1);
   OUT_RING(ring, A5XX_HLSQ_CS_CONFIG_CONSTOBJECTOFFSET(0) |
                     A5XX_HLSQ_CS_CONFIG_SHADEROBJOFFSET(0) |
                     A5XX_HLSQ_CS_CONFIG_ENABLED);

   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CNTL, 1);
   OUT_RING(ring, A5XX_HLSQ_CS_CNTL_INSTRLEN(instrlen) |
                     COND(pipeline->buffer_count + pipeline->resource_usage.image_count > 0, A5XX_HLSQ_CS_CNTL_SSBO_ENABLE));

   OUT_PKT4(ring, REG_A5XX_SP_CS_CONFIG, 1);
   OUT_RING(ring, A5XX_SP_CS_CONFIG_CONSTOBJECTOFFSET(0) |
                     A5XX_SP_CS_CONFIG_SHADEROBJOFFSET(0) |
                     A5XX_SP_CS_CONFIG_ENABLED);

   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONSTLEN, 2);
   OUT_RING(ring, align(v->constlen, 4) / 4); /* HLSQ_CS_CONSTLEN */
   OUT_RING(ring, instrlen);                  /* HLSQ_CS_INSTRLEN */

   OUT_PKT4(ring, REG_A5XX_TPL1_CS_TEX_COUNT, 1);
   OUT_RING(ring, pipeline->resource_usage.images ? ~0u : v->num_samp);

   uint32_t per_fiber_size = v->pvtmem_size;
   uint32_t per_sp_size = pipeline->private_per_sp;

   OUT_PKT4(ring, REG_A5XX_SP_CS_OBJ_START, 6);
   OUT_RELOC(ring, pipeline->bo, 0, 0, 0); /* SP_CS_OBJ_START */
   OUT_RING(ring, A5XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(per_fiber_size) |
                     A5XX_SP_CS_PVT_MEM_PARAM_HWSTACKOFFSET(per_sp_size));
   if (v->pvtmem_size > 0) { /* SP_CS_PVT_MEM_ADDR */
      OUT_RELOC(ring, pipeline->private_bo, 0, 0, 0);
      fd_ringbuffer_attach_bo(ring, pipeline->private_bo);
   } else {
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
   }
   OUT_RING(ring, A5XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(per_sp_size));

   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, 0x01f00000);

   uint32_t local_invocation_id, work_group_id;
   local_invocation_id =
      ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
   work_group_id = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);

   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CNTL_0, 2);
   OUT_RING(ring, A5XX_HLSQ_CS_CNTL_0_WGIDCONSTID(work_group_id) |
                     A5XX_HLSQ_CS_CNTL_0_UNK0(INVALID_REG) |
                     A5XX_HLSQ_CS_CNTL_0_UNK1(INVALID_REG) |
                     A5XX_HLSQ_CS_CNTL_0_LOCALIDREGID(local_invocation_id));
   OUT_RING(ring, 0x1);

   if (instrlen > 0) {
      /* preload the shader into the instruction cache: */
      OUT_PKT7(ring, CP_LOAD_STATE4, 3);
      OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(0) |
                        CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                        CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
                        CP_LOAD_STATE4_0_NUM_UNIT(instrlen));
      OUT_RELOC(ring, pipeline->bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER), 0);
   }
}

static void
emit_const(struct fd_ringbuffer *ring, uint32_t constid, uint32_t sizedwords,
           const uint32_t *dwords)
{
   uint32_t align_sz;

   assert((constid % 4) == 0);

   align_sz = align(sizedwords, 4);

   OUT_PKT7(ring, CP_LOAD_STATE4, 3 + align_sz);
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(constid / 4) |
                     CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                     CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
                     CP_LOAD_STATE4_0_NUM_UNIT(DIV_ROUND_UP(sizedwords, 4)));
   OUT_RING(ring, CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) |
                     CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
   OUT_RING(ring, CP_LOAD_STATE4_2_EXT_SRC_ADDR_HI(0));
   for (unsigned i = 0; i < sizedwords; i++) {
      OUT_RING(ring, dwords[i]);
   }

   /* Zero-pad to multiple of 4 dwords */
   for (uint32_t i = sizedwords; i < align_sz; i++) {
      OUT_RING(ring, 0);
   }
}


static void
rd_emit_buffers(struct rd_device *device, struct fd_ringbuffer *ring,
                 const struct rd_dispatch *dispatch)
{
   unsigned count = dispatch->pipeline->buffer_count;
   if (!count)
      return;
   OUT_PKT7(ring, CP_LOAD_STATE4, 3 + 2 * count);
   OUT_RING(ring, CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
      CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SSBO) | CP_LOAD_STATE4_0_NUM_UNIT(count));
   OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
   OUT_RING(ring, 0);
   for (unsigned i = 0; i < count; i++) {
      bool metadata = dispatch->sampling_addresses && i == dispatch->pipeline->sampling_buffer;
      const struct rd_descriptor *desc = metadata ? NULL :
         &dispatch->descriptors[dispatch->pipeline->buffer_descriptors[i]];
      uint32_t bytes = metadata ? 128 : desc->buffer ? align64(desc->range, 4) : 0;
      OUT_RING(ring, A5XX_SSBO_1_0_WIDTH(bytes & 0xffff));
      OUT_RING(ring, A5XX_SSBO_1_1_HEIGHT(bytes >> 16));
   }
   OUT_PKT7(ring, CP_LOAD_STATE4, 3 + 2 * count);
   OUT_RING(ring, CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
      CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SSBO) | CP_LOAD_STATE4_0_NUM_UNIT(count));
   OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_UBO));
   OUT_RING(ring, 0);
   for (unsigned i = 0; i < count; i++) {
      bool metadata = dispatch->sampling_addresses && i == dispatch->pipeline->sampling_buffer;
      const struct rd_descriptor *desc = metadata ? NULL :
         &dispatch->descriptors[dispatch->pipeline->buffer_descriptors[i]];
      if (metadata) {
         OUT_RELOC(ring, dispatch->sampling_addresses, 0, 0, 0);
         for (unsigned j = 0; j < 16; j++)
            if (dispatch->sampling_bos[j])
               fd_ringbuffer_attach_bo(ring, dispatch->sampling_bos[j]);
      } else if (desc->buffer && desc->buffer->memory)
         OUT_RELOC(ring, desc->buffer->memory->bo,
                    desc->buffer->offset + desc->offset, 0, 0);
      else
         OUT_RELOC(ring, device->control, 0, 0, 0);
   }
}

static void
rd_emit_constants(struct fd_ringbuffer *ring, const struct rd_dispatch *dispatch)
{
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   const struct ir3_const_state *state = ir3_const_state(v);
   emit_const(ring, 0, MIN2(RD_MAX_PUSH_CONSTANTS_DWORDS, v->constlen * 4), dispatch->push);
   if (v->constant_data_size) {
      if (ir3_const_can_upload(&state->allocs, IR3_CONST_ALLOC_UBO_PTRS,
                              v->constlen)) {
         unsigned base = state->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4;
         unsigned count = align(state->num_ubos, 2);
         OUT_PKT7(ring, CP_LOAD_STATE4, 3 + 2 * count);
         OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) |
            CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
            CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
            CP_LOAD_STATE4_0_NUM_UNIT(count / 2));
         OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
         OUT_RING(ring, 0);
         for (unsigned i = 0; i < count; i++) {
            if (i == (unsigned)state->consts_ubo.idx) {
               OUT_RELOC(ring, dispatch->pipeline->bo,
                          v->info.constant_data_offset, 0, 0);
            } else {
               OUT_RING(ring, 0);
               OUT_RING(ring, 0);
            }
         }
      }
      for (unsigned i = 0; i < state->ubo_state.num_enabled; i++) {
         const struct ir3_ubo_range *range = &state->ubo_state.range[i];
         if (range->offset >= 16 * v->constlen)
            continue;
         unsigned size = MIN2(range->end - range->start,
                              16 * v->constlen - range->offset);
         if (size)
            emit_const(ring, range->offset / 4, size / 4,
               (const uint32_t *)((const uint8_t *)v->bin +
                  v->info.constant_data_offset + range->start));
      }
   }
   unsigned base = state->allocs.max_const_offset_vec4 * 4;
   if (v->imm_state.count && base < v->constlen * 4)
      /* emit_const zero-pads; only read immediate dwords that exist. */
      emit_const(ring, base, MIN2(v->imm_state.count,
                                v->constlen * 4 - base), v->imm_state.values);
}

static void
rd_emit_driver_params(struct fd_ringbuffer *ring, const struct rd_dispatch *dispatch,
                      const uint32_t group_base[3])
{
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   const struct ir3_const_state *state = ir3_const_state(v);
   if (v->need_driver_params) {
      struct ir3_driver_params_cs params = {
         .num_work_groups_x = dispatch->grid[0],
         .num_work_groups_y = dispatch->grid[1],
         .num_work_groups_z = dispatch->grid[2],
         .work_dim = 3,
         .base_group_x = dispatch->base[0] + group_base[0],
         .base_group_y = dispatch->base[1] + group_base[1],
         .base_group_z = dispatch->base[2] + group_base[2],
         .subgroup_size = 16,
         .subgroup_id_shift = 4,
         .local_group_size_x = v->local_size[0],
         .local_group_size_y = v->local_size[1],
         .local_group_size_z = v->local_size[2],
      };
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4;
      unsigned available = base < v->constlen * 4 ? v->constlen * 4 - base : 0;
      unsigned size = MIN2(state->num_driver_params, available);
      if (size)
         emit_const(ring, base, size, (const uint32_t *)&params);
   }
}

static struct fd_fence *
rd_flush_submit(struct rd_device *device, struct fd_submit *submit,
                bool use_fence_fd)
{
   bool diag = device->diag.id != 0;
   int64_t start = diag ? os_time_get_nano() : 0;
   int in_fence_fd = device->submit_in_fence_fd;
   device->submit_in_fence_fd = -1;
   struct fd_fence *fence = fd_submit_flush(submit, in_fence_fd, use_fence_fd);
   if (in_fence_fd >= 0)
      close(in_fence_fd);
   /* Readiness includes the kernel submit and any requested output fd,
    * but not waiting for GPU completion. */
   if (fence)
      fd_fence_flush(fence);
   if (diag) {
      device->diag.submit_ready_ns += os_time_get_nano() - start;
      if (use_fence_fd && (!fence || !fence->use_fence_fd || fence->fence_fd < 0))
         device->diag.out_fence_export_failures++;
   }
   return fence;
}

static void
rd_fence_report(int fd, const char *phase, uint64_t submit_id)
{
#ifdef SYNC_IOC_FILE_INFO
   struct sync_file_info info = {0};
   if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) {
      fprintf(stderr, "RADISH_FENCE_DEBUG phase=%s submit=%" PRIu64 " query_errno=%d\n",
              phase, submit_id, errno);
      return;
   }
   struct sync_fence_info fences[64];
   if (info.num_fences > ARRAY_SIZE(fences))
      return;
   info.sync_fence_info = (uintptr_t)fences;
   if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0)
      return;
   fprintf(stderr, "RADISH_FENCE_DEBUG phase=%s submit=%" PRIu64 " name=%.*s status=%d count=%u"
           " host_ns=%" PRId64 "\n", phase, submit_id, 32, info.name,
           info.status, info.num_fences, os_time_get_nano());
   for (uint32_t i = 0; i < MIN2(info.num_fences, ARRAY_SIZE(fences)); i++)
      fprintf(stderr, "RADISH_FENCE_COMPONENT phase=%s submit=%" PRIu64 " index=%u driver=%.*s"
              " timeline=%.*s status=%d timestamp_ns=%" PRIu64 "\n",
              phase, submit_id, i, 32, fences[i].driver_name, 32, fences[i].obj_name,
              fences[i].status, (uint64_t)fences[i].timestamp_ns);
#endif
}

struct rd_debug_buffer_fence {
   int fd;
   uint32_t handle;
};

void
rd_render_timing_report(struct rd_device *device, struct fd_bo *bo,
                        int64_t start_ns, bool gmem, VkResult result)
{
   int64_t host_ns = os_time_get_nano() - start_ns;
   uint64_t ticks[4] = {0};
   bool valid = result == VK_SUCCESS &&
      !fd_bo_cpu_prep(bo, device->pipe, FD_BO_PREP_READ | FD_BO_PREP_NOSYNC);
   void *map = valid ? fd_bo_map(bo) : NULL;
   valid &= map != NULL;
   if (valid) {
      __sync_synchronize();
      memcpy(ticks, map, sizeof(ticks));
      valid = ticks[1] == UINT64_C(0x1964a5a55a5acafe) &&
         ticks[3] == UINT64_C(0xe69b5a5aa5a53501) &&
         ticks[0] && ticks[0] != UINT64_MAX && ticks[2] != UINT64_MAX &&
         ticks[2] > ticks[0] && ticks[2] - ticks[0] <= UINT64_C(96000000);
   }
   uint64_t gpu_ns = valid ? fd_ticks_to_ns(ticks[2] - ticks[0]) : 0;
   valid &= gpu_ns <= (uint64_t)host_ns + 1000000;
   fprintf(stderr, "RADISH_GPU_RENDER_TIMING valid=%u start_ticks=%" PRIu64
           " stop_ticks=%" PRIu64 " gpu_ns=%" PRIu64 " host_ns=%" PRId64 " result=%d path=%s\n",
           (unsigned)valid, ticks[0], ticks[2], valid ? gpu_ns : 0, host_ns, result,
           gmem ? "gmem" : "direct");
   if (valid && fd_bo_size(bo) >= 32 + sizeof(struct rd_render_detail_header)) {
      struct rd_render_detail_header header;
      memcpy(&header, (uint8_t *)map + 32, sizeof(header));
      if (header.magic != RD_RENDER_DETAIL_MAGIC)
         return;
      uint64_t needed = 32 + sizeof(header) +
         (uint64_t)header.capacity * sizeof(struct rd_render_detail_slot);
      if (header.count > header.capacity || header.capacity > RD_RENDER_DETAIL_MAX_SLOTS ||
          needed > fd_bo_size(bo))
         return;
      uint64_t phase_ticks[RD_RENDER_DETAIL_PHASE_COUNT] = {0};
      uint32_t phase_samples[RD_RENDER_DETAIL_PHASE_COUNT] = {0};
      uint64_t draw_ticks[64] = {0};
      uint32_t draw_samples[64] = {0};
      uint32_t invalid = 0;
      const struct rd_render_detail_slot *slots = (void *)((uint8_t *)map + 32 + sizeof(header));
      for (unsigned i = 0; i < header.count; i++) {
         struct rd_render_detail_slot slot;
         memcpy(&slot, &slots[i], sizeof(slot));
         if (slot.phase >= RD_RENDER_DETAIL_PHASE_COUNT || slot.start < ticks[0] ||
             slot.stop > ticks[2] || slot.stop < slot.start) {
            invalid++;
            continue;
         }
         phase_ticks[slot.phase] += slot.stop - slot.start;
         phase_samples[slot.phase]++;
         if ((slot.phase == RD_RENDER_DETAIL_CLEAR || slot.phase == RD_RENDER_DETAIL_DRAW) &&
             slot.draw < ARRAY_SIZE(draw_ticks)) {
            draw_ticks[slot.draw] += slot.stop - slot.start;
            draw_samples[slot.draw]++;
         }
      }
      const char *names[] = {"load", "clear", "draw", "store"};
      for (unsigned phase = 0; phase < RD_RENDER_DETAIL_PHASE_COUNT; phase++)
         if (phase_samples[phase])
            fprintf(stderr, "RADISH_GPU_RENDER_PHASE format=%u size=%ux%u path=%s phase=%s"
                    " gpu_ns=%" PRIu64 " samples=%u invalid=%u truncated=%u\n",
                    header.format, header.width, header.height, gmem ? "gmem" : "direct",
                    names[phase], fd_ticks_to_ns(phase_ticks[phase]), phase_samples[phase],
                    invalid, header.truncated);
      for (unsigned draw = 0; draw < ARRAY_SIZE(draw_ticks); draw++)
         if (draw_samples[draw])
            fprintf(stderr, "RADISH_GPU_RENDER_DRAW format=%u index=%u gpu_ns=%" PRIu64
                    " samples=%u invalid=%u truncated=%u\n", header.format, draw,
                    fd_ticks_to_ns(draw_ticks[draw]), draw_samples[draw], invalid, header.truncated);
   }
}

static unsigned
rd_snapshot_buffer_fences(struct rd_device *device, struct fd_submit *submit,
                           struct rd_debug_buffer_fence fences[8])
{
   if (!debug_get_option_fence_debug() ||
       fd_device_version(device->fd) < FD_VERSION_SOFTPIN)
      return 0;
   const struct fd_submit_sp *sp = to_fd_submit_sp(submit);
   unsigned count = 0;
   for (unsigned i = 0; i < sp->nr_bos && count < 8; i++) {
      struct fd_bo *bo = sp->bos[i];
      if (!(bo->alloc_flags & FD_BO_SHARED))
         continue;
      int fd = fd_bo_dmabuf(bo);
      if (fd < 0)
         continue;
      struct dma_buf_export_sync_file info = { .flags = DMA_BUF_SYNC_RW, .fd = -1 };
      int result = ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &info);
      struct stat stat;
      uint64_t inode = fstat(fd, &stat) == 0 ? stat.st_ino : 0;
      close(fd);
      if (result < 0 || info.fd < 0) {
         /* Do not leak a partially exported sync file on an error path. */
         if (info.fd >= 0)
            close(info.fd);
         continue;
      }
      fences[count++] = (struct rd_debug_buffer_fence) {info.fd, bo->handle};
      fprintf(stderr, "RADISH_SHARED_BO_DEBUG submit=%" PRIu64 " handle=%u inode=%" PRIu64 "\n",
              device->submit_count, bo->handle, inode);
      char phase[64];
      snprintf(phase, sizeof(phase), "bo-before-%u", bo->handle);
      rd_fence_report(info.fd, phase, device->submit_count);
   }
   return count;
}

void
rd_flush(struct rd_device *device, struct fd_ringbuffer *ring)
{
   uint32_t seqno = ++device->seqno;
   OUT_PKT7(ring, CP_EVENT_WRITE, 4);
   OUT_RING(ring, CACHE_FLUSH_TS);
   OUT_RELOC(ring, device->control, 0, 0, 0);
   OUT_RING(ring, seqno);
   OUT_PKT7(ring, CP_WAIT_REG_MEM, 6);
   OUT_RING(ring, CP_WAIT_REG_MEM_0_FUNCTION(WRITE_EQ) |
                  CP_WAIT_REG_MEM_0_POLL(POLL_MEMORY));
   OUT_RELOC(ring, device->control, 0, 0, 0);
   OUT_RING(ring, seqno);
   OUT_RING(ring, ~0u);
   OUT_RING(ring, CP_WAIT_REG_MEM_5_DELAY_LOOP_CYCLES(16));
   rd_trace_submit_end(device, ring);
}

VkResult
rd_finish_submit(struct rd_device *device, struct fd_submit *submit,
                  struct fd_ringbuffer *ring, struct rd_submit_profile *profile,
                  struct rd_gpu_elapsed *sample)
{
   device->submit_count++;
   int64_t start = profile ? os_time_get_nano() : 0;
   bool timing = debug_get_option_wait_timing();
   bool diag = device->diag.id != 0;
   int64_t t0 = device->trace || timing ? os_time_get_nano() : 0;
   int debug_fd = debug_get_option_fence_debug() && device->submit_in_fence_fd >= 0 ?
      os_dupfd_cloexec(device->submit_in_fence_fd) : -1;
   if (debug_fd >= 0)
      rd_fence_report(debug_fd, "input-before", device->submit_count);
   else if (debug_get_option_fence_debug())
      fprintf(stderr, "RADISH_FENCE_DEBUG phase=no-input submit=%" PRIu64 "\n", device->submit_count);
   struct rd_debug_buffer_fence debug_buffers[8];
   unsigned debug_buffer_count = rd_snapshot_buffer_fences(device, submit, debug_buffers);
   struct fd_fence *fence = rd_flush_submit(device, submit, false);
   VkResult result = VK_ERROR_DEVICE_LOST;
   if (fence) {
      int64_t t1 = device->trace || timing || diag ? os_time_get_nano() : 0;
      bool failed = fd_device_version(device->fd) >= FD_VERSION_SOFTPIN &&
                    fence->submit_error;
      int wait = failed ? fence->submit_error :
         fd_pipe_wait_timeout(device->pipe, fence, 5000000000ull);
      int64_t t2 = device->trace || timing || diag ? os_time_get_nano() : 0;
      if (diag && !failed)
         device->diag.completion_wait_ns += t2 - t1;
      if (device->trace) {
         device->trace->flush_ns += t1 - t0;
         device->trace->wait_ns += t2 - t1;
      }
      if (timing)
         fprintf(stderr, "RADISH_WAIT_TIMING type=submit id=%" PRIu64 " vk_id=%" PRIu64
                 " host_start_ns=%" PRId64 " host_done_ns=%" PRId64
                 " flush_ns=%" PRId64 " wait_ns=%" PRId64 " result=%d\n",
                 device->submit_count, device->diag.id, t0, t2, t1 - t0, t2 - t1, wait);
      if (!wait) {
         uint64_t faults = 0;
         if (!fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) &&
             faults == device->faults)
            result = VK_SUCCESS;
      }
   }
   int64_t done = profile ? os_time_get_nano() : 0;
   if (profile) {
      int64_t elapsed = done - start;
      profile->total_ns += elapsed;
      profile->max_ns = MAX2(profile->max_ns, elapsed);
   }
   rd_gpu_elapsed_finish(device, sample, result, start, done);
   if (debug_fd >= 0) {
      rd_fence_report(debug_fd, "input-after", device->submit_count);
      close(debug_fd);
   }
   for (unsigned i = 0; i < debug_buffer_count; i++) {
      char phase[64];
      snprintf(phase, sizeof(phase), "bo-after-%u", debug_buffers[i].handle);
      rd_fence_report(debug_buffers[i].fd, phase, device->submit_count);
      close(debug_buffers[i].fd);
   }
   if (fence)
      fd_fence_del(fence);
   fd_ringbuffer_del(ring);
   fd_submit_del(submit);
   return result;
}

static void
rd_window_report(const char *action, const char *reason,
                 const struct rd_submit_window *window, VkResult result)
{
   static int counter;
   if (!debug_get_option_deferred_resource_diagnostics() ||
       p_atomic_inc_return(&counter) > 256)
      return;
   fprintf(stderr, "RADISH_DEFERRED_%s slots=%u chunks=%u cs_bytes=%u bo_refs=%u metadata_bytes=%zu backing_bytes=%u reason=%s result=%d\n",
      action, window->count, window->chunks, window->cs_bytes,
      window->bo_refs, window->metadata_bytes, window->backing_bytes, reason, result);
   fflush(stderr);
}

static VkResult
rd_window_drain(struct rd_device *device, struct rd_submit_window *window,
                const char *reason)
{
   if (!window->count)
      return VK_SUCCESS;
   struct fd_fence *last = window->pending[window->count - 1].fence;
   VkResult result = VK_ERROR_DEVICE_LOST;
   bool timing = debug_get_option_wait_timing();
   bool diag = device->diag.id != 0;
   int64_t t0 = device->trace || timing || diag ? os_time_get_nano() : 0;
   int wait = fd_pipe_wait_timeout(device->pipe, last, 5000000000ull);
   int64_t done = device->trace || timing || diag ? os_time_get_nano() : 0;
   if (diag) {
      unsigned index = rd_drain_index(reason);
      device->diag.drain_count[index]++;
      device->diag.drain_ns[index] += done - t0;
      device->diag.completion_wait_ns += done - t0;
   }
   if (device->trace)
      device->trace->wait_ns += done - t0;
   if (timing)
      fprintf(stderr, "RADISH_WAIT_TIMING type=drain reason=%s id=%" PRIu64
              " vk_id=%" PRIu64 " slots=%u"
              " host_start_ns=%" PRId64 " host_done_ns=%" PRId64 " wait_ns=%" PRId64 " result=%d\n",
              reason, device->submit_count, device->diag.id, window->count, t0, done, done - t0, wait);
   if (!wait) {
      uint64_t faults = 0;
      if (!fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) &&
          faults == device->faults)
         result = VK_SUCCESS;
   }
   rd_window_report("DRAIN", reason, window, result);
   for (unsigned i = 0; i < window->count; i++) {
      if (window->pending[i].timing_bo) {
         rd_render_timing_report(device, window->pending[i].timing_bo,
                                 window->pending[i].timing_start_ns,
                                 window->pending[i].timing_gmem, result);
         fd_bo_del(window->pending[i].timing_bo);
      }
      fd_fence_del(window->pending[i].fence);
      fd_ringbuffer_del(window->pending[i].ring);
      fd_submit_del(window->pending[i].submit);
   }
   memset(window, 0, sizeof(*window));
   return result;
}

static VkResult
rd_window_reap(struct rd_device *device, struct rd_submit_window *window)
{
   unsigned completed = 0;
   VkResult result = VK_SUCCESS;
   while (completed < window->count) {
      struct rd_pending_submit *pending = &window->pending[completed];
      int wait = fd_pipe_wait_timeout(device->pipe, pending->fence, 0);
      if (wait == -ETIMEDOUT)
         break;
      if (wait) {
         result = VK_ERROR_DEVICE_LOST;
         break;
      }
      if (pending->timing_bo) {
         rd_render_timing_report(device, pending->timing_bo, pending->timing_start_ns,
                                 pending->timing_gmem, VK_SUCCESS);
         fd_bo_del(pending->timing_bo);
      }
      fd_fence_del(pending->fence);
      fd_ringbuffer_del(pending->ring);
      fd_submit_del(pending->submit);
      completed++;
   }
   if (!completed)
      return result;
   window->count -= completed;
   if (window->count) {
      memmove(window->pending, window->pending + completed,
              window->count * sizeof(window->pending[0]));
      memset(window->pending + window->count, 0,
             completed * sizeof(window->pending[0]));
      window->chunks = window->cs_bytes = window->bo_refs = window->backing_bytes = 0;
      window->metadata_bytes = 0;
      for (unsigned i = 0; i < window->count; i++) {
         const struct rd_pending_submit *pending = &window->pending[i];
         window->chunks += pending->chunks;
         window->cs_bytes += pending->cs_bytes;
         window->bo_refs += pending->bo_refs;
         window->metadata_bytes += pending->metadata_bytes;
         for (unsigned k = 0; k < pending->cs_backing_count; k++) {
            bool seen = false;
            for (unsigned j = 0; j < i && !seen; j++)
               for (unsigned m = 0; m < window->pending[j].cs_backing_count; m++)
                  seen |= window->pending[j].cs_backings[m] == pending->cs_backings[k];
            if (!seen)
               window->backing_bytes += pending->cs_backings[k]->size;
         }
      }
   } else {
      memset(window, 0, sizeof(*window));
   }
   uint64_t faults = 0;
   if (fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) || faults != device->faults)
      return VK_ERROR_DEVICE_LOST;
   return result;
}

static VkResult
rd_window_reserve(struct rd_device *device, struct rd_submit_window *window)
{
   VkResult result = rd_window_reap(device, window);
   if (result != VK_SUCCESS || window->count < ARRAY_SIZE(window->pending))
      return result;
   if (!debug_get_option_window_wait_oldest())
      return rd_window_drain(device, window, "capacity-reserve");
   bool timing = debug_get_option_wait_timing();
   bool diag = device->diag.id != 0;
   int64_t start = device->trace || timing || diag ? os_time_get_nano() : 0;
   int wait = fd_pipe_wait_timeout(device->pipe, window->pending[0].fence, 5000000000ull);
   int64_t done = device->trace || timing || diag ? os_time_get_nano() : 0;
   if (diag) {
      device->diag.oldest_waits++;
      device->diag.oldest_wait_ns += done - start;
   }
   if (device->trace)
      device->trace->wait_ns += done - start;
   if (timing)
      fprintf(stderr, "RADISH_WAIT_TIMING type=capacity id=%" PRIu64 " vk_id=%" PRIu64 " slots=%u"
              " host_start_ns=%" PRId64 " host_done_ns=%" PRId64 " wait_ns=%" PRId64 " result=%d\n",
              device->submit_count, device->diag.id, window->count, start, done, done - start, wait);
   result = wait ? VK_ERROR_DEVICE_LOST : rd_window_reap(device, window);
   rd_window_report("WAIT", "capacity-oldest", window, result);
   if (result == VK_SUCCESS && window->count >= ARRAY_SIZE(window->pending))
      return VK_ERROR_DEVICE_LOST;
   return result;
}

static bool
rd_transfer_buffer_range(const struct rd_buffer *buffer, VkDeviceSize offset, VkDeviceSize size)
{
   return buffer && buffer->memory && buffer->memory->bo &&
      buffer->offset <= buffer->memory->vk.size &&
      buffer->vk.size <= buffer->memory->vk.size - buffer->offset &&
      offset <= buffer->vk.size && size <= buffer->vk.size - offset;
}

/* Execution validates usage and backing even for zero-sized transfers. */
static bool
rd_transfer_valid(enum rd_command_type type, const struct rd_transfer *transfer)
{
   if (type < RD_CMD_COPY || type > RD_CMD_UPDATE ||
       !transfer->dst || !(transfer->dst->vk.usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
       !rd_transfer_buffer_range(transfer->dst, transfer->dst_offset, transfer->size))
      return false;
   if (type == RD_CMD_COPY)
      return transfer->src && (transfer->src->vk.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) &&
         rd_transfer_buffer_range(transfer->src, transfer->src_offset, transfer->size);
   if ((transfer->dst_offset | transfer->size) & 3)
      return false;
   return type != RD_CMD_UPDATE ||
      (transfer->size <= 65536 && (!transfer->size || transfer->data));
}

static bool
rd_transfer_gpu_supported(enum rd_command_type type, const struct rd_transfer *transfer)
{
   if (!rd_transfer_valid(type, transfer))
      return false;
   if (!transfer->size)
      return true;
   VkDeviceSize alignment = transfer->dst->offset + transfer->dst_offset;
   if (type == RD_CMD_COPY)
      alignment |= transfer->src->offset + transfer->src_offset;
   return !((alignment | transfer->size) & 3);
}

static bool
rd_queue_submit_has_render(const struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      const struct rd_command_buffer *command = container_of(submit->command_buffers[i],
         struct rd_command_buffer, vk);
      util_dynarray_foreach(&command->commands, struct rd_command, recorded) {
         if (recorded->type == RD_CMD_RENDER)
            return true;
      }
   }
   return false;
}

static bool rd_window_dispatch_supported(struct rd_device *device,
                                         const struct rd_dispatch_record *record);
static bool rd_render_query_before_work(const struct rd_render *render);

static bool
rd_compute_can_defer(bool async, bool deferred, bool indirect, bool pipeline_ok)
{
   return (async || deferred) && !indirect && pipeline_ok;
}

static bool
rd_publish_signal_fences(bool opt_in, bool profile, bool trace, bool softpin,
                         uint32_t signal_count)
{
   return opt_in && !profile && !trace && softpin && signal_count > 0;
}

static bool
rd_async_queue_submit_supported(struct rd_device *device, struct vk_queue_submit *submit,
                                bool small_copies, const struct rd_command **last_work,
                                uint32_t *last_work_buffer)
{
   bool debug = debug_get_option_async_queue_sync_debug();
   bool supported = true;
   if (vk_queue_submit_has_bind(submit))
      return false;

   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct rd_command_buffer *command = container_of(submit->command_buffers[i],
         struct rd_command_buffer, vk);
      util_dynarray_foreach(&command->commands, struct rd_command, recorded) {
         if (recorded->type == RD_CMD_BARRIER)
            continue;
         *last_work = recorded;
         *last_work_buffer = i;
         if (recorded->type == RD_CMD_DISPATCH &&
             rd_window_dispatch_supported(device, &recorded->dispatch))
            continue;
         if (recorded->type >= RD_CMD_COPY && recorded->type <= RD_CMD_UPDATE &&
             rd_transfer_gpu_supported(recorded->type, &recorded->transfer))
            continue;
         if (recorded->type == RD_CMD_IMAGE_COPY &&
             rd_image_copy_gpu_supported(device, &recorded->image_transfer, small_copies))
            continue;
         if (recorded->type == RD_CMD_RENDER && recorded->render->has_timestamp)
            return false;
         if (recorded->type == RD_CMD_RENDER && rd_render_query_before_work(recorded->render) &&
             (submit->wait_count || device->submit_in_fence_fd >= 0)) {
            if (debug)
               fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP empty-render-query\n");
            return false;
         }
         if (recorded->type != RD_CMD_RENDER) {
            if (debug) {
               fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP command=%u\n",
                       (unsigned)recorded->type);
               if (recorded->type == RD_CMD_IMAGE_COPY) {
                  const struct rd_image_transfer *copy = &recorded->image_transfer;
                  fprintf(stderr, "RADISH_ASYNC_COPY_SKIP src_format=%u dst_format=%u row_bytes=%" PRIu64
                          " rows=%u slices=%u src_offset=%" PRIu64 " dst_offset=%" PRIu64
                          " src_pitch=%" PRIu64 " dst_pitch=%" PRIu64 " lanes=%u\n",
                          copy->src_image ? copy->src_image->vk.format : 0,
                          copy->dst_image ? copy->dst_image->vk.format : 0,
                          (uint64_t)copy->row_bytes, copy->rows, copy->slices,
                          (uint64_t)copy->src_offset, (uint64_t)copy->dst_offset,
                          (uint64_t)copy->src_row_pitch, (uint64_t)copy->dst_row_pitch, copy->lane_step);
               }
            }
            if (!debug)
               return false;
            supported = false;
            continue;
         }
         /* The render-level predicate already walks every draw. Evaluate it
          * once, rather than making a multi-indirect render quadratic. */
         bool native_indirect_checked = false;
         util_dynarray_foreach(&recorded->render->draws, struct rd_draw, draw) {
            if (!draw->indirect || native_indirect_checked)
               continue;
            native_indirect_checked = true;
            if (!rd_render_native_indirect_supported(device, recorded->render)) {
               if (debug)
                  fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP indirect-draw\n");
               return false;
            }
            /* GMEM resolves indirect arguments on the CPU while recording the
             * ring, before the exported wait fence is submitted to the kernel. */
            if (rd_execute_render_gmem_supported(device, recorded->render)) {
               if (debug)
                  fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP indirect-gmem\n");
               return false;
            }
         }
      }
   }
   return supported;
}

static bool
rd_render_query_before_work(const struct rd_render *render)
{
   return !util_dynarray_num_elements(&render->draws, struct rd_draw) &&
          util_dynarray_num_elements(&render->queries, struct rd_render_query);
}

static bool
rd_render_exports_fence(const struct rd_render *render)
{
   if (render->view_mask || render->layers != 1 ||
       render->depth.view || render->stencil.view)
      return false;
   for (unsigned i = 0; i < render->color_count; i++) {
      if (render->color[i].resolve)
         return false;
   }
   return true;
}

/* Group consecutive query-free renders into one low-level submit. Barriers
 * between them stay in the batch: the pass boundaries already keep cache
 * maintenance in the command stream. */
static unsigned
rd_render_batch_count(struct rd_device *device, const struct rd_command *first,
                      const struct rd_command *end, unsigned *renders)
{
   unsigned count = 0, nrenders = 0;
   for (const struct rd_command *command = first; command < end; command++) {
      if (command->type == RD_CMD_BARRIER) {
         count++;
         continue;
      }
      if (command->type != RD_CMD_RENDER || nrenders >= 4 ||
          !rd_render_exports_fence(command->render) ||
          !rd_render_batch_supported(device, command->render))
         break;
      count++;
      nrenders++;
   }
   *renders = nrenders;
   return count;
}

static unsigned
rd_gmem_next_subpass(const struct rd_command *first, const struct rd_command *end)
{
   if (first->render->gmem_subpass_role != RD_GMEM_SUBPASS_PRODUCER)
      return 0;
   const struct rd_command *second = first + 1;
   while (second < end && second->type == RD_CMD_BARRIER && second->render_pass_barrier)
      second++;
   return second < end && second->type == RD_CMD_RENDER &&
      second->render->gmem_subpass_role == RD_GMEM_SUBPASS_CONSUMER ? second - first : 0;
}

/* Use the submitting command's fence only if no other work follows it. */
static bool
rd_render_tail_fence(const struct rd_command *render, const struct rd_command *last_work,
                     bool async, uint32_t signal_count)
{
   return async && signal_count && render == last_work &&
      rd_render_exports_fence(render->render) && debug_get_option_async_render_fence();
}

static bool
rd_sync_value_supported(struct rd_device *device, struct vk_sync *sync,
                        uint64_t value, bool export)
{
   if (!sync)
      return false;
   if (!(sync->flags & VK_SYNC_IS_TIMELINE))
      return value == 0 && (export ? sync->type->export_sync_file != NULL :
                                     sync->type->import_sync_file != NULL);
   return vk_sync_as_drm_syncobj(sync) && device->vk.sync &&
      device->vk.sync->transfer &&
      (export ? sync->type->export_sync_file != NULL :
                sync->type->import_sync_file != NULL);
}

static VkResult
rd_sync_file_create_binary(struct rd_device *device, struct vk_sync **sync_out)
{
   struct rd_physical_device *physical =
      container_of(device->vk.physical, struct rd_physical_device, vk);
   return vk_sync_create(&device->vk, &physical->sync_type, 0, 0, sync_out);
}

static VkResult
rd_export_sync_file_at_value(struct rd_device *device, struct vk_sync *sync,
                             uint64_t value, int *fd_out)
{
   if (!(sync->flags & VK_SYNC_IS_TIMELINE)) {
      if (value != 0)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      return vk_sync_export_sync_file(&device->vk, sync, fd_out);
   }

   struct vk_drm_syncobj *src = vk_sync_as_drm_syncobj(sync);
   if (!src || !device->vk.sync || !device->vk.sync->transfer)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   struct vk_sync *binary = NULL;
   VkResult result = rd_sync_file_create_binary(device, &binary);
   if (result != VK_SUCCESS)
      return result;
   struct vk_drm_syncobj *dst = vk_sync_as_drm_syncobj(binary);
   int err = device->vk.sync->transfer(device->vk.sync, dst->syncobj, 0,
                                        src->syncobj, value, 0);
   result = err ? VK_ERROR_FEATURE_NOT_PRESENT :
      vk_sync_export_sync_file(&device->vk, binary, fd_out);
   vk_sync_destroy(&device->vk, binary);
   return result;
}

static VkResult
rd_import_sync_file_at_value(struct rd_device *device, struct vk_sync *sync,
                             uint64_t value, int fd)
{
   if (!(sync->flags & VK_SYNC_IS_TIMELINE)) {
      if (value != 0)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      return vk_sync_import_sync_file(&device->vk, sync, fd);
   }

   struct vk_drm_syncobj *dst = vk_sync_as_drm_syncobj(sync);
   if (!dst || !device->vk.sync || !device->vk.sync->transfer)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   struct vk_sync *binary = NULL;
   VkResult result = rd_sync_file_create_binary(device, &binary);
   if (result != VK_SUCCESS)
      return result;
   struct vk_drm_syncobj *src = vk_sync_as_drm_syncobj(binary);
   result = vk_sync_import_sync_file(&device->vk, binary, fd);
   if (result == VK_SUCCESS) {
      int err = device->vk.sync->transfer(device->vk.sync, dst->syncobj, value,
                                           src->syncobj, 0, 0);
      if (err)
         result = VK_ERROR_FEATURE_NOT_PRESENT;
   }
   vk_sync_destroy(&device->vk, binary);
   return result;
}

static bool
rd_async_syncs_supported(struct rd_device *device,
                        const struct vk_queue_submit *submit)
{
   bool debug = debug_get_option_async_queue_sync_debug();
   for (uint32_t i = 0; i < submit->wait_count; i++) {
      const struct vk_sync_wait *wait = &submit->waits[i];
      if (!rd_sync_value_supported(device, wait->sync, wait->wait_value,
                                   true)) {
         if (debug)
            fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP wait=%u value=%" PRIu64
                    " flags=%x export=%u\n", i,
                    wait->wait_value, wait->sync ? wait->sync->flags : 0,
                    wait->sync && wait->sync->type->export_sync_file);
         return false;
      }
   }
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      const struct vk_sync_signal *signal = &submit->signals[i];
      if (!rd_sync_value_supported(device, signal->sync,
                                   signal->signal_value, false)) {
         if (debug)
            fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP signal=%u value=%" PRIu64
                    " flags=%x import=%u\n", i,
                    signal->signal_value, signal->sync ? signal->sync->flags : 0,
                    signal->sync && signal->sync->type->import_sync_file);
         return false;
      }
   }
   return true;
}

static VkResult
rd_export_waits(struct rd_device *device, const struct vk_queue_submit *submit,
                int *fd_out)
{
   int merged = -1;
   for (uint32_t i = 0; i < submit->wait_count; i++) {
      int fd = -1;
      VkResult result = rd_export_sync_file_at_value(device,
         submit->waits[i].sync, submit->waits[i].wait_value, &fd);
      if (result != VK_SUCCESS) {
         if (fd >= 0)
            close(fd);
         if (merged >= 0)
            close(merged);
         return result;
      }
      if (fd < 0)
         continue;
      if (merged < 0) {
         merged = fd;
         continue;
      }
      int next = sync_merge("radish queue waits", merged, fd);
      close(merged);
      close(fd);
      if (next < 0)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      merged = next;
   }
   *fd_out = merged;
   return VK_SUCCESS;
}

/* A GPU fault must not be masked by a signaled out-fence: the sync_file
 * becomes signaled even when the work faulted, so re-check the fault
 * counter (baseline taken at device creation) before importing. */
static bool
rd_device_faulted(struct rd_device *device)
{
   uint64_t faults = 0;
   return fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) ||
      faults != device->faults;
}

static VkResult
rd_signal_submit_fence(struct rd_device *device, struct rd_submit_window *window,
                      uint32_t signal_count, const struct vk_sync_signal *signals)
{
   struct fd_fence *fence = window->pending[window->count - 1].fence;
   if (rd_device_faulted(device))
      return VK_ERROR_DEVICE_LOST;
   uint32_t imported = 0;
   if (fence->use_fence_fd && fence->fence_fd >= 0) {
      for (; imported < signal_count; imported++) {
         VkResult result = rd_import_sync_file_at_value(device, signals[imported].sync,
                                                        signals[imported].signal_value,
                                                        fence->fence_fd);
         if (result != VK_SUCCESS)
            break;
      }
   }
   if (imported == signal_count) {
      if (device->diag.id && signal_count)
         device->diag.fence_imported = true;
      return VK_SUCCESS;
   }

   VkResult result = rd_window_drain(device, window, "signal-fallback");
   if (result != VK_SUCCESS)
      return result;
   result = vk_sync_signal_many(&device->vk, signal_count - imported, signals + imported);
   if (device->diag.id && result == VK_SUCCESS)
      device->diag.cpu_signalled = true;
   return result;
}

static VkResult
rd_submit_sync_marker(struct rd_device *device,
                      struct rd_submit_window *window,
                      uint32_t signal_count,
                      const struct vk_sync_signal *signals)
{
   VkResult reap_result = rd_window_reserve(device, window);
   if (reap_result != VK_SUCCESS)
      return reap_result;

   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   rd_flush(device, ring);
   device->submit_count++;
   struct fd_fence *fence = rd_flush_submit(device, submit, signal_count > 0);
   if (!fence) {
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_DEVICE_LOST;
   }
   if (fence->submit_error) {
      fd_fence_del(fence);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_DEVICE_LOST;
   }

   window->pending[window->count++] = (struct rd_pending_submit) {
      .submit = submit,
      .ring = ring,
      .fence = fence,
   };

   return rd_signal_submit_fence(device, window, signal_count, signals);
}

VkResult
rd_queue_drain_pending(struct rd_device *device)
{
   return rd_window_drain(device, &device->submit_window, "queue-idle");
}

static bool
rd_window_pipeline(struct rd_device *device, const struct rd_pipeline *p, bool indirect)
{
   if (!p || indirect || p->resource_count < 1 || p->resource_count > 5 ||
       p->descriptor_count != p->resource_count)
      return false;
   const struct ir3_shader_variant *v = p->variant;
   if (!v)
      return false;
   const uint64_t threads = (uint64_t)v->local_size[0] *
      v->local_size[1] * v->local_size[2];
   const uint64_t wave_size = (uint64_t)device->info.threadsize_base *
      (v->info.double_threadsize ? 2 : 1);
   if (!wave_size)
      return false;
   const uint64_t resident_threads = v->has_barrier ?
      DIV_ROUND_UP(threads, wave_size) * wave_size : wave_size;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 ||
       fd_device_version(device->fd) < FD_VERSION_SOFTPIN ||
       p->sampling_nir || p->sampling_variants || !p->batch_local_memory ||
       p->linear_subgroups || p->linear_barriers ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       v->pvtmem_size || v->constant_data_size || v->info.preamble_instrs_count ||
       p->private_bo || !threads || threads > 128 ||
       resident_threads * ir3_shader_halfregs(v) > 4096 ||
       v->shared_size > 16384 || v->num_ssbos != p->resource_count ||
       p->buffer_count != p->resource_count ||
       p->resource_usage.texture_count || p->resource_usage.sampler_count ||
       p->resource_usage.image_count || p->sampling_mask || v->image_mapping.num_tex)
      return false;
   for (unsigned i = 0; i < p->resource_count; i++) {
      if (p->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
         return false;
   }
   return true;
}

static bool
rd_native_indirect_supported(struct rd_device *device, const struct rd_pipeline *p,
                             const struct rd_buffer *buffer, VkDeviceSize offset)
{
   if (!debug_get_option_native_indirect() || device->trace ||
       debug_get_bool_option("RADISH_PROFILE", false) ||
       !rd_window_pipeline(device, p, false) || !buffer || !buffer->memory ||
       !buffer->memory->bo || (offset & 3) || offset > buffer->vk.size ||
       sizeof(VkDispatchIndirectCommand) > buffer->vk.size - offset ||
       buffer->offset > UINT32_MAX || offset > UINT32_MAX - buffer->offset ||
       sizeof(VkDispatchIndirectCommand) > UINT32_MAX - buffer->offset - offset)
      return false;
   const struct ir3_shader_variant *v = p->variant;
   /* Native execution cannot apply the CPU's workgroup chunk budget. Keep
    * barrier/shared-memory and looping kernels on the validated chunk path. */
   if (v->has_barrier || v->shared_size || v->loops || v->instrlen > 32 ||
       p->packed_1d_barrier || v->info.double_threadsize)
      return false;
   if (v->need_driver_params) {
      const struct ir3_const_state *state = ir3_const_state(v);
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
      /* Dwords, not bytes: A5xx's IR3 upload unit is four vec4s. */
      unsigned size = align(state->num_driver_params, 16);
      if (!size || size > sizeof(struct ir3_driver_params_cs) / 4 ||
          (base & 3) || base > v->constlen || size > (v->constlen - base) * 4)
         return false;
   }
   return true;
}

static bool
rd_ring_backings(struct fd_ringbuffer *ring, struct fd_bo **bos, unsigned max,
                 unsigned *count, uint64_t *bytes)
{
   const struct fd_ringbuffer_sp *rp = to_fd_ringbuffer_sp(ring);
   *count = 0;
   *bytes = 0;
   for (unsigned i = 0; i <= rp->u.nr_cmds; i++) {
      bool finalized = i < rp->u.nr_cmds;
      struct fd_bo *bo = finalized ? rp->u.cmds[i].ring_bo : rp->ring_bo;
      uint64_t size = finalized ? rp->u.cmds[i].size :
         (uint64_t)((char *)ring->cur - (char *)ring->start);
      struct fd_bo *backing = bo->handle ? bo : fd_bo_heap_block(bo);
      bool seen = false;
      for (unsigned j = 0; j < *count; j++)
         seen |= bos[j] == backing;
      if (!seen) {
         if (*count == max)
            return false;
         bos[(*count)++] = backing;
      }
      *bytes += size;
   }
   return true;
}

/* Renders need only bounded GPU-side memory, not the compact single
 * suballocated ring compute chunks use. A Phoc frame render emits a long
 * single command stream over its full 1080x2160 sysmem surface, so the
 * strict shape checks would force a CPU-GPU round trip per frame. Bounded
 * ceilings only: eight window entries stay under 8 MiB of command stream. */
static bool
rd_window_footprint_render(struct fd_submit *submit, struct fd_ringbuffer *ring,
                           struct fd_bo **backing, unsigned *references,
                           size_t *metadata)
{
   const struct fd_submit_sp *sp = to_fd_submit_sp(submit);
   const struct fd_ringbuffer_sp *rp = to_fd_ringbuffer_sp(ring);
   if (sp->suballoc_ring || !sp->ring_pool.parent)
      return false;
   struct fd_bo *bo = rp->ring_bo;
   *backing = bo->handle ? bo : fd_bo_heap_block(bo);
   if (!*backing || (*backing)->size > 4 * 1024 * 1024)
      return false;
   *references = sp->nr_bos + sp->nr_suballoc_bos;
   *metadata = sizeof(*sp) + sizeof(*rp) + sizeof(struct fd_fence) + 4096 +
      (sp->max_bos + sp->max_suballoc_bos) * sizeof(struct fd_bo *) +
      rp->u.max_cmds * sizeof(struct fd_cmd_sp) +
      2 * sizeof(struct hash_table) +
       (sp->bo_table->size + sp->suballoc_bo_table->size) * sizeof(struct hash_entry);
   if (sp->bo_access)
      *metadata += sizeof(struct hash_table) + sp->bo_access->size * sizeof(struct hash_entry);
   return *metadata <= 1024 * 1024 && *references <= 512;
}

static bool
rd_window_footprint(struct fd_submit *submit, struct fd_ringbuffer *ring,
                    uint32_t *initial_start, struct fd_bo **backing,
                    unsigned *references, size_t *metadata)
{
   const struct fd_submit_sp *sp = to_fd_submit_sp(submit);
   const struct fd_ringbuffer_sp *rp = to_fd_ringbuffer_sp(ring);
   if (ring->start != initial_start || ring->size != 32768 ||
       rp->u.nr_cmds != 1 || rp->u.max_cmds > 5 ||
       sp->nr_bos > 12 || sp->max_bos > 20 ||
       sp->nr_suballoc_bos > 12 || sp->max_suballoc_bos > 20 ||
       sp->bo_table->size > 43 || sp->suballoc_bo_table->size > 43 ||
       sp->suballoc_ring || !sp->ring_pool.parent ||
       (uint64_t)sp->ring_pool.parent->element_size *
          sp->ring_pool.parent->num_elements + sizeof(void *) > 4096)
      return false;
   struct fd_bo *bo = rp->ring_bo;
   *backing = bo->handle ? bo : fd_bo_heap_block(bo);
   if (!*backing || (*backing)->size > 4 * 1024 * 1024)
      return false;
   *references = sp->nr_bos + sp->nr_suballoc_bos;
   *metadata = sizeof(*sp) + sizeof(*rp) + sizeof(struct fd_fence) + 4096 +
      (sp->max_bos + sp->max_suballoc_bos) * sizeof(struct fd_bo *) +
      rp->u.max_cmds * sizeof(struct fd_cmd_sp) +
      2 * sizeof(struct hash_table) +
       (sp->bo_table->size + sp->suballoc_bo_table->size) * sizeof(struct hash_entry);
   if (sp->bo_access)
      *metadata += sizeof(struct hash_table) + sp->bo_access->size * sizeof(struct hash_entry);
   return *metadata <= 16384;
}

static VkResult
rd_finish_dispatch_submit(struct rd_device *device, struct fd_submit *submit,
                          struct fd_ringbuffer *ring,
                          struct rd_submit_profile *profile,
                          struct rd_gpu_elapsed *sample,
                          struct rd_submit_window *window,
                          uint32_t *initial_start, unsigned chunks,
                          bool render, bool tail_fence)
{
   if (!window)
      return rd_finish_submit(device, submit, ring, profile, sample);
   VkResult reap_result = rd_window_reserve(device, window);
   if (reap_result != VK_SUCCESS) {
      rd_window_drain(device, window, "reap-error");
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return reap_result;
   }
   device->submit_count++;
   int64_t t0 = device->trace ? os_time_get_nano() : 0;
   struct fd_fence *fence = rd_flush_submit(device, submit,
       (render && device->submit_out_fence) || device->publish_signal_fence || tail_fence);
   if (device->trace)
      device->trace->flush_ns += os_time_get_nano() - t0;
   if (!fence) {
      rd_window_drain(device, window, "error");
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_DEVICE_LOST;
   }
   if (fence->submit_error) {
      rd_window_drain(device, window, "error");
      fd_fence_del(fence);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return VK_ERROR_DEVICE_LOST;
   }
   struct fd_bo *backing = NULL;
   unsigned references = 0;
   size_t metadata = 0;
   bool bounded = render ?
      rd_window_footprint_render(submit, ring, &backing, &references, &metadata) :
      rd_window_footprint(submit, ring, initial_start,
                          &backing, &references, &metadata);
   struct fd_bo *backings[4];
   unsigned backing_count = 0;
   uint64_t cs_bytes = 0;
   bool segments = bounded &&
      rd_ring_backings(ring, backings, ARRAY_SIZE(backings), &backing_count, &cs_bytes);
   uint64_t new_backing_bytes = 0;
   for (unsigned i = 0; segments && i < backing_count; i++) {
      bool seen = false;
      for (unsigned j = 0; j < window->count && !seen; j++)
         for (unsigned k = 0; k < window->pending[j].cs_backing_count; k++)
            seen |= window->pending[j].cs_backings[k] == backings[i];
      if (!seen)
         new_backing_bytes += backings[i]->size;
   }
   const uint64_t backing_bytes = (uint64_t)window->backing_bytes + new_backing_bytes;
   if (!segments || backing_bytes > 4 * 1024 * 1024) {
      VkResult before = rd_window_drain(device, window, "fallback");
      bool diag = device->diag.id != 0;
      int64_t w0 = device->trace || diag ? os_time_get_nano() : 0;
      VkResult result = fd_pipe_wait_timeout(device->pipe, fence, 5000000000ull) ?
         VK_ERROR_DEVICE_LOST : VK_SUCCESS;
      int64_t w1 = device->trace || diag ? os_time_get_nano() : 0;
      if (diag)
         device->diag.completion_wait_ns += w1 - w0;
      if (device->trace)
         device->trace->wait_ns += w1 - w0;
      uint64_t faults = 0;
      if (fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) ||
          faults != device->faults)
         result = VK_ERROR_DEVICE_LOST;
      if (render && device->render_timing_bo)
         rd_render_timing_report(device, device->render_timing_bo,
                                 device->render_timing_start_ns,
                                 device->render_timing_gmem, result);
      fd_fence_del(fence);
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return before == VK_SUCCESS ? result : before;
   }
   struct rd_pending_submit *pending = &window->pending[window->count++];
   *pending = (struct rd_pending_submit) {
      .submit = submit, .ring = ring, .fence = fence,
      .chunks = chunks, .cs_bytes = cs_bytes, .bo_refs = references,
      .metadata_bytes = metadata,
      .timing_bo = render && device->render_timing_bo ? fd_bo_ref(device->render_timing_bo) : NULL,
      .timing_start_ns = device->render_timing_start_ns,
      .timing_gmem = device->render_timing_gmem,
   };
   pending->cs_backing_count = backing_count;
   memcpy(pending->cs_backings, backings, backing_count * sizeof(*backings));
   window->chunks += chunks;
   window->cs_bytes += cs_bytes;
   window->bo_refs += references;
   window->metadata_bytes += metadata;
   window->backing_bytes = backing_bytes;
   rd_window_report("ENQUEUE", "gpu", window, VK_SUCCESS);
   if (window->count == ARRAY_SIZE(window->pending) &&
       !debug_get_option_window_wait_oldest())
      return rd_window_drain(device, window, "capacity");
   return VK_SUCCESS;
}

VkResult
rd_finish_window_submit(struct rd_device *device, struct fd_submit *submit,
                        struct fd_ringbuffer *ring,
                        struct rd_submit_window *window,
                        uint32_t *initial_ring_start, bool render)
{
   return rd_finish_dispatch_submit(device, submit, ring, NULL, NULL, window,
                                     initial_ring_start, 1, render, false);
}

VkResult
rd_query_timestamp(struct rd_device *device, struct rd_query_pool *pool,
                    uint64_t *value)
{
   if (!pool->bo || !pool->map)
      return VK_ERROR_UNKNOWN;
   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   cs_restore_emit(ring, device);
   OUT_PKT7(ring, CP_WAIT_FOR_IDLE, 0);
   rd_gpu_elapsed_emit(ring, pool->bo, 0);
   OUT_PKT7(ring, CP_WAIT_FOR_IDLE, 0);
   rd_flush(device, ring);
   VkResult result = rd_finish_submit(device, submit, ring, NULL, NULL);
   if (result != VK_SUCCESS)
      return result;
   if (fd_bo_cpu_prep(pool->bo, device->pipe, FD_BO_PREP_READ | FD_BO_PREP_NOSYNC))
      return VK_ERROR_DEVICE_LOST;
   __sync_synchronize();
   memcpy(value, pool->map, sizeof(*value));
   return VK_SUCCESS;
}

static void
rd_emit_dispatch_chunk(struct rd_device *device, struct fd_ringbuffer *ring,
                       const struct rd_dispatch *dispatch,
                       const uint32_t grid[3], const uint32_t base[3],
                       bool first_chunk, struct rd_gpu_elapsed *sample)
{
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   if (device->trace)
      device->trace->chunks++;
   if (first_chunk) {
      rd_trace_submit_begin(device, ring);
      cs_restore_emit(ring, device);
      if (sample && sample->bo)
         rd_gpu_elapsed_emit(ring, sample->bo, 0);
      cs_program_emit(ring, dispatch->pipeline);
      rd_emit_constants(ring, dispatch);
      rd_emit_buffers(device, ring, dispatch);
      rd_emit_shader_resources(device, ring, dispatch);
      rd_emit_image_constants(ring, dispatch);
   }
   rd_emit_driver_params(ring, dispatch, base);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_NDRANGE_0, 7);
   OUT_RING(ring, A5XX_HLSQ_CS_NDRANGE_0_KERNELDIM(3) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX(v->local_size[0] - 1) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY(v->local_size[1] - 1) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(v->local_size[2] - 1));
   for (unsigned i = 0; i < 3; i++) {
      OUT_RING(ring, v->local_size[i] * grid[i]);
      OUT_RING(ring, 0);
   }
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_KERNEL_GROUP_X, 3);
   OUT_RING(ring, 1);
   OUT_RING(ring, 1);
   OUT_RING(ring, 1);
   OUT_PKT7(ring, CP_EXEC_CS, 4);
   OUT_RING(ring, 0);
   OUT_RING(ring, grid[0]);
   OUT_RING(ring, grid[1]);
   OUT_RING(ring, grid[2]);
   OUT_WFI5(ring);
}

static void
rd_emit_indirect_driver_params(struct fd_ringbuffer *ring,
                               const struct rd_dispatch *dispatch, struct fd_bo *params_bo)
{
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   const struct ir3_const_state *state = ir3_const_state(v);
   const struct ir3_driver_params_cs params = {
      .work_dim = 3, .subgroup_size = 16, .subgroup_id_shift = 4,
      .local_group_size_x = v->local_size[0],
      .local_group_size_y = v->local_size[1],
      .local_group_size_z = v->local_size[2],
   };
   STATIC_ASSERT(offsetof(struct ir3_driver_params_cs, num_work_groups_x) == 0);
   STATIC_ASSERT(offsetof(struct ir3_driver_params_cs, num_work_groups_y) == 4);
   STATIC_ASSERT(offsetof(struct ir3_driver_params_cs, num_work_groups_z) == 8);
   OUT_PKT7(ring, CP_MEM_WRITE, 2 + sizeof(params) / 4);
   OUT_RELOC(ring, params_bo, 0, 0, 0);
   const uint32_t *words = (const uint32_t *)&params;
   for (unsigned i = 0; i < sizeof(params) / 4; i++)
      OUT_RING(ring, words[i]);
   OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
   /* The application supplies exactly 12 bytes, not a padded vec4. */
   for (unsigned i = 0; i < 3; i++) {
      OUT_PKT7(ring, CP_MEM_TO_MEM, 5);
      OUT_RING(ring, 0);
      OUT_RELOC(ring, params_bo, i * 4, 0, 0);
      OUT_RELOC(ring, dispatch->indirect->memory->bo,
         dispatch->indirect->offset + dispatch->indirect_offset + i * 4, 0, 0);
   }
   OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
   OUT_WFI5(ring);
   unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
   OUT_PKT7(ring, CP_LOAD_STATE4, 3);
   /* Match the 16-dword A5xx allocation checked by native eligibility. */
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) |
      CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
      CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
      CP_LOAD_STATE4_0_NUM_UNIT(align(state->num_driver_params, 16) / 4));
   OUT_RELOC(ring, params_bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS), 0);
}

static void
rd_emit_indirect_dispatch(struct fd_ringbuffer *ring, const struct rd_dispatch *dispatch)
{
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_NDRANGE_0, 7);
   OUT_RING(ring, A5XX_HLSQ_CS_NDRANGE_0_KERNELDIM(3) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX(v->local_size[0] - 1) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY(v->local_size[1] - 1) |
      A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(v->local_size[2] - 1));
   for (unsigned i = 0; i < 6; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_KERNEL_GROUP_X, 3);
   for (unsigned i = 0; i < 3; i++)
      OUT_RING(ring, 1);
   OUT_PKT7(ring, CP_EXEC_CS_INDIRECT, 4);
   OUT_RING(ring, 0);
   OUT_RELOC(ring, dispatch->indirect->memory->bo,
      dispatch->indirect->offset + dispatch->indirect_offset, 0, 0);
   OUT_RING(ring, A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEX(v->local_size[0] - 1) |
      A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEY(v->local_size[1] - 1) |
      A5XX_CP_EXEC_CS_INDIRECT_3_LOCALSIZEZ(v->local_size[2] - 1));
   OUT_WFI5(ring);
}

static VkResult
rd_execute_native_indirect(struct rd_device *device, const struct rd_dispatch *dispatch,
                            struct rd_submit_window *window)
{
   for (unsigned i = 0; i < dispatch->pipeline->descriptor_count; i++) {
      if ((dispatch->pipeline->used_descriptors & (UINT64_C(1) << i)) &&
          !rd_descriptor_ready(&dispatch->descriptors[i], false))
         return VK_ERROR_UNKNOWN;
   }
   struct fd_bo *params = NULL;
   if (dispatch->pipeline->variant->need_driver_params) {
      params = fd_bo_new(device->fd, sizeof(struct ir3_driver_params_cs), FD_BO_NOMAP,
                         "radish-indirect-params");
      if (!params)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   struct fd_submit *submit = fd_submit_new(device->pipe);
   struct fd_ringbuffer *ring = submit ? fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE) : NULL;
   if (!ring) {
      if (submit)
         fd_submit_del(submit);
      if (params)
         fd_bo_del(params);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   uint32_t *initial_start = ring->start;
   cs_restore_emit(ring, device);
   cs_program_emit(ring, dispatch->pipeline);
   rd_emit_constants(ring, dispatch);
   rd_emit_buffers(device, ring, dispatch);
   rd_emit_shader_resources(device, ring, dispatch);
   rd_emit_image_constants(ring, dispatch);
   /* Prior same-pipe submits end with a completed CACHE_FLUSH_TS. Restore
    * invalidates UCHE; no CPU readback or completion drain is needed here. */
   if (params)
      rd_emit_indirect_driver_params(ring, dispatch, params);
   rd_emit_indirect_dispatch(ring, dispatch);
   rd_flush(device, ring);
   VkResult result = rd_finish_window_submit(device, submit, ring, window,
                                             initial_start, false);
   /* Relocations retain both argument and parameter BOs through completion. */
   if (params)
      fd_bo_del(params);
   return result;
}

static bool
rd_shared_batch_resources(const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   if (pipeline->resource_count != 4 || pipeline->descriptor_count != 4 ||
       pipeline->buffer_count != 4 || pipeline->used_descriptors != UINT64_C(15) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 4 || v->constant_data_size ||
       pipeline->linear_subgroups || pipeline->linear_barriers || pipeline->packed_1d_barrier ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts)
      return false;
   for (unsigned i = 0; i < 4; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   uint64_t resident_threads = (uint64_t)v->local_size[0] *
      v->local_size[1] * v->local_size[2];
   return resident_threads * ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_short_buffer_batch_resources(struct rd_device *device,
                                 const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   const unsigned short_instruction_slots = 32 * 32 / 2;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 ||
       v->local_size[0] != 16 || v->local_size[1] != 1 || v->local_size[2] != 4 ||
       v->loops || v->has_barrier || v->shared_size || v->pvtmem_size ||
       v->constant_data_size || v->info.double_threadsize || v->info.preamble_instrs_count ||
       !v->info.instrs_count || v->info.instrs_count > short_instruction_slots * 8 ||
       v->info.instrs_per_cat[6] > short_instruction_slots ||
       pipeline->resource_count != 2 || pipeline->descriptor_count != 2 ||
       pipeline->buffer_count != 2 || pipeline->used_descriptors != UINT64_C(3) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 2 ||
       pipeline->linear_subgroups || pipeline->linear_barriers || pipeline->packed_1d_barrier ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts)
      return false;
   for (unsigned i = 0; i < 2; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return (uint64_t)device->info.threadsize_base * ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_long_binary_batch_resources(struct rd_device *device,
                               const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 ||
       v->local_size[0] != 128 || v->local_size[1] != 1 || v->local_size[2] != 1 ||
       v->loops || v->has_barrier || v->shared_size || v->pvtmem_size ||
       v->constant_data_size || v->info.double_threadsize || v->info.preamble_instrs_count ||
       v->instrlen > 202 || v->info.max_reg + 1 > 16 || v->info.max_half_reg + 1 > 12 ||
       !pipeline->batch_local_memory || pipeline->private_bo ||
       pipeline->resource_count != 3 || pipeline->descriptor_count != 3 ||
       pipeline->buffer_count != 3 || pipeline->used_descriptors != UINT64_C(7) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 3 ||
       pipeline->linear_subgroups || pipeline->linear_barriers || pipeline->packed_1d_barrier ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       pipeline->layout->push_range_count != 1 ||
       pipeline->layout->push_ranges[0].offset != 0 ||
       pipeline->layout->push_ranges[0].size != 116 ||
       pipeline->layout->push_ranges[0].stageFlags != VK_SHADER_STAGE_COMPUTE_BIT)
      return false;
   for (unsigned i = 0; i < 3; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return (uint64_t)device->info.threadsize_base * ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_packed_quant_batch_resources(struct rd_device *device,
                                const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   const bool mm = pipeline->logical_local_size[0] == 64 &&
      v->local_size[0] == 32 && v->shared_size == 4096 && (v->loops == 3 || v->loops == 4);
   const bool mv = pipeline->logical_local_size[0] == 128 &&
      v->local_size[0] == 64 && v->shared_size == 512 && (v->loops == 2 || v->loops == 3);
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 || (!mm && !mv) ||
       pipeline->logical_local_size[1] != 1 || pipeline->logical_local_size[2] != 1 ||
       v->local_size[1] != 2 || v->local_size[2] != 1 || !v->has_barrier ||
       !pipeline->packed_1d_barrier || !pipeline->batch_local_memory ||
       pipeline->linear_subgroups || pipeline->linear_barriers ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       v->pvtmem_size || v->constant_data_size || v->info.double_threadsize ||
       v->info.preamble_instrs_count || v->instrlen > (mm && v->loops == 4 ? 54 : 53) ||
       v->info.max_reg + 1 > 12 || v->info.max_half_reg + 1 > 12 ||
       pipeline->resource_count != 3 || pipeline->descriptor_count != 3 ||
       pipeline->buffer_count != 3 || pipeline->used_descriptors != UINT64_C(7) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 3 ||
       pipeline->layout->push_range_count != 1 ||
       pipeline->layout->push_ranges[0].offset != 0 ||
       pipeline->layout->push_ranges[0].size != 68 ||
       pipeline->layout->push_ranges[0].stageFlags != VK_SHADER_STAGE_COMPUTE_BIT)
      return false;
   for (unsigned i = 0; i < 3; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return (uint64_t)v->local_size[0] * v->local_size[1] * v->local_size[2] *
      ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_packed_rms_batch_resources(struct rd_device *device,
                                const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 ||
       pipeline->logical_local_size[0] != 128 || v->local_size[0] != 64 ||
       v->shared_size != 512 || v->loops != 2 ||
       pipeline->logical_local_size[1] != 1 || pipeline->logical_local_size[2] != 1 ||
       v->local_size[1] != 2 || v->local_size[2] != 1 || !v->has_barrier ||
       !pipeline->packed_1d_barrier || !pipeline->batch_local_memory ||
       pipeline->linear_subgroups || pipeline->linear_barriers ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       v->pvtmem_size || v->constant_data_size || v->info.double_threadsize ||
       v->info.preamble_instrs_count || v->instrlen > 477 ||
       v->info.max_reg + 1 > 10 || v->info.max_half_reg + 1 > 12 ||
       pipeline->resource_count != 3 || pipeline->descriptor_count != 3 ||
       pipeline->buffer_count != 3 ||
       (pipeline->used_descriptors & UINT64_C(5)) != UINT64_C(5) ||
       (pipeline->used_descriptors & ~UINT64_C(7)) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 3 ||
       pipeline->layout->push_range_count != 1 ||
       pipeline->layout->push_ranges[0].offset != 0 ||
       pipeline->layout->push_ranges[0].size != 116 ||
       pipeline->layout->push_ranges[0].stageFlags != VK_SHADER_STAGE_COMPUTE_BIT)
      return false;
   for (unsigned i = 0; i < 3; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return (uint64_t)v->local_size[0] * v->local_size[1] * v->local_size[2] *
      ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_local_two_buffer_batch_resources(struct rd_device *device,
                                const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   const bool transpose = pipeline->logical_local_size[0] == 32 &&
      pipeline->logical_local_size[1] == 4 && v->local_size[0] == 32 &&
      v->local_size[1] == 4 && !pipeline->packed_1d_barrier &&
      v->shared_size == 4224 && v->loops == 3 && v->instrlen <= 73 &&
      v->info.max_reg + 1 <= 8 && v->info.max_half_reg + 1 <= 16;
   const bool norm = pipeline->logical_local_size[0] == 128 &&
      pipeline->logical_local_size[1] == 1 && v->local_size[0] == 64 &&
      v->local_size[1] == 2 && pipeline->packed_1d_barrier &&
      v->shared_size == 1024 && v->loops == 2 && v->instrlen <= 30 &&
      v->info.max_reg + 1 <= 8 && v->info.max_half_reg + 1 <= 2;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 || (!transpose && !norm) ||
       pipeline->logical_local_size[2] != 1 || v->local_size[2] != 1 ||
       !v->has_barrier || !pipeline->batch_local_memory ||
       pipeline->linear_subgroups || pipeline->linear_barriers ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       v->pvtmem_size || v->constant_data_size || v->info.double_threadsize ||
       v->info.preamble_instrs_count ||
       pipeline->resource_count != 2 || pipeline->descriptor_count != 2 ||
       pipeline->buffer_count != 2 || pipeline->used_descriptors != UINT64_C(3) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != 2 ||
       pipeline->layout->push_range_count != 1 ||
       pipeline->layout->push_ranges[0].offset != 0 ||
       pipeline->layout->push_ranges[0].size != 120 ||
       pipeline->layout->push_ranges[0].stageFlags != VK_SHADER_STAGE_COMPUTE_BIT)
      return false;
   for (unsigned i = 0; i < 2; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return (uint64_t)v->local_size[0] * v->local_size[1] * v->local_size[2] *
      ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_packed_attention_batch_resources(struct rd_device *device,
                                    const struct rd_pipeline *pipeline)
{
   const struct ir3_shader_variant *v = pipeline->variant;
   const bool mm = v->shared_size == 8704 && v->instrlen <= 358 &&
      v->info.max_reg + 1 <= 48 && v->info.max_half_reg + 1 <= 48;
   const bool mv = v->shared_size == 256 && v->instrlen <= 536 &&
      v->info.max_reg + 1 <= 12 && v->info.max_half_reg + 1 <= 48;
   const bool softmax = v->shared_size == 128 && v->instrlen <= 65 &&
      v->loops == 3 && v->info.max_reg + 1 <= 10 && v->info.max_half_reg + 1 <= 9;
   const unsigned buffers = mm ? 3 : mv ? 5 : 4;
   const unsigned push_size = mv ? 52 : 68;
   if (fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) != 506 || (!mm && !mv && !softmax) ||
       pipeline->logical_local_size[0] != 32 || pipeline->logical_local_size[1] != 1 ||
       pipeline->logical_local_size[2] != 1 || v->local_size[0] != 16 ||
       v->local_size[1] != 2 || v->local_size[2] != 1 || !v->has_barrier ||
       !pipeline->packed_1d_barrier || !pipeline->batch_local_memory ||
       pipeline->linear_subgroups || pipeline->linear_barriers ||
       v->shader_options.workgroup_resident_threads ||
       !v->shader_options.nir_options.a5xx_ssbo_size_consts ||
       v->pvtmem_size || v->constant_data_size || v->info.double_threadsize ||
       v->info.preamble_instrs_count ||
       pipeline->resource_count != buffers || pipeline->descriptor_count != buffers ||
       pipeline->buffer_count != buffers ||
       (pipeline->used_descriptors & UINT64_C(7)) != UINT64_C(7) ||
       (pipeline->used_descriptors & ~((UINT64_C(1) << buffers) - 1)) ||
       pipeline->resource_usage.texture_count || pipeline->resource_usage.sampler_count ||
       pipeline->resource_usage.image_count || pipeline->sampling_mask ||
       v->image_mapping.num_tex || v->num_ssbos != buffers ||
       pipeline->layout->push_range_count != 1 ||
       pipeline->layout->push_ranges[0].offset != 0 ||
       pipeline->layout->push_ranges[0].size != push_size ||
       pipeline->layout->push_ranges[0].stageFlags != VK_SHADER_STAGE_COMPUTE_BIT)
      return false;
   for (unsigned i = 0; i < buffers; i++) {
      if (pipeline->resources[i].type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
          pipeline->resources[i].buffer_slot != i || pipeline->buffer_descriptors[i] != i)
         return false;
   }
   return UINT64_C(32) * ir3_shader_halfregs(v) <= 4096;
}

static bool
rd_compute_tail_batch(bool tail_fence, const uint32_t base[3], const uint32_t grid[3],
                      const uint32_t dispatch_grid[3])
{
   return tail_fence && base[0] + grid[0] == dispatch_grid[0] &&
          base[1] + grid[1] == dispatch_grid[1] &&
          base[2] + grid[2] == dispatch_grid[2];
}

static VkResult
rd_execute_dispatch(struct rd_device *device, const struct rd_dispatch *dispatch,
                     struct rd_submit_profile *profile, struct rd_submit_window *window,
                     bool tail_fence)
{
   if (!dispatch->grid[0] || !dispatch->grid[1] || !dispatch->grid[2])
      return VK_SUCCESS;
   for (unsigned i = 0; i < dispatch->pipeline->descriptor_count; i++) {
      const struct rd_descriptor *desc = &dispatch->descriptors[i];
      if ((dispatch->pipeline->used_descriptors & (UINT64_C(1) << i)) &&
          !rd_descriptor_ready(desc, false))
         return VK_ERROR_UNKNOWN;
   }
   const struct ir3_shader_variant *v = dispatch->pipeline->variant;
   if (window && (profile || !rd_window_pipeline(device, dispatch->pipeline, dispatch->indirect))) {
      VkResult drained = rd_window_drain(device, window, "unsupported");
      if (drained != VK_SUCCESS)
         return drained;
      window = NULL;
   }
   uint32_t tile[3], budget = v->has_barrier ? 1 : 64;
   int64_t shared_groups = debug_get_option_shared_groups();
   const bool packed_shared = dispatch->pipeline->packed_1d_barrier &&
      (rd_packed_quant_batch_resources(device, dispatch->pipeline) ||
       rd_packed_attention_batch_resources(device, dispatch->pipeline) ||
       rd_packed_rms_batch_resources(device, dispatch->pipeline) ||
       rd_local_two_buffer_batch_resources(device, dispatch->pipeline));
   if (v->has_barrier &&
       ((uint64_t)v->local_size[0] * v->local_size[1] * v->local_size[2] <= 32 || packed_shared) &&
       shared_groups >= 1 && shared_groups <= 8)
      budget = shared_groups;
   bool tiled_x2 = debug_get_option_tiled_groups_x() == 2 &&
      dispatch->grid[0] >= 2 &&
      fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
      v->local_size[0] == 16 && v->local_size[1] == 8 &&
      v->local_size[2] == 1 && v->has_barrier && v->loops == 4 &&
      v->shared_size == 16384 && !v->pvtmem_size &&
      !v->info.double_threadsize && v->info.max_reg + 1 <= 16 &&
      v->info.max_half_reg == -1 &&
      dispatch->pipeline->descriptor_count == 4 && v->instrlen == 31;
   if (tiled_x2)
      budget = 2;
   /* Experiment knobs: workgroups per CP_EXEC_CS chunk. */
   const int64_t barrier_groups = debug_get_option_barrier_groups();
   const int64_t plain_groups = debug_get_option_groups();
   if (v->has_barrier && barrier_groups >= 1 && barrier_groups <= 65535)
      budget = barrier_groups;
   if (!v->has_barrier && plain_groups >= 1 && plain_groups <= 65535)
      budget = plain_groups;
   for (unsigned i = 0; i < 3; i++) {
      if (dispatch->grid[i] > 65535)
         return VK_ERROR_FEATURE_NOT_PRESENT;
      tile[i] = MIN2(budget, dispatch->grid[i]);
      budget /= tile[i];
   }
   int64_t requested_chunks = debug_get_option_batch_chunks();
   unsigned max_chunks = 1;
   if (!v->loops && !v->has_barrier &&
       (v->instrlen <= 32 || rd_short_buffer_batch_resources(device, dispatch->pipeline) ||
        rd_long_binary_batch_resources(device, dispatch->pipeline)) &&
       ((requested_chunks >= 1 && requested_chunks <= 4) || requested_chunks == 8))
      max_chunks = requested_chunks;
   if ((requested_chunks == 2 || requested_chunks == 4 || requested_chunks == 8) &&
       (rd_packed_quant_batch_resources(device, dispatch->pipeline) ||
        rd_packed_attention_batch_resources(device, dispatch->pipeline) ||
        rd_packed_rms_batch_resources(device, dispatch->pipeline) ||
        rd_local_two_buffer_batch_resources(device, dispatch->pipeline)))
      max_chunks = requested_chunks;
   int64_t tiled_chunks = debug_get_option_tiled_batch_chunks();
   if ((tiled_chunks == 2 || tiled_chunks == 4 || tiled_chunks == 8) &&
       fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
       v->local_size[0] == 16 && v->local_size[1] == 8 &&
       v->local_size[2] == 1 && v->has_barrier &&
       ((v->loops == 4 && v->shared_size == 16384) ||
        (v->loops == 3 && v->shared_size == 10240 &&
         dispatch->pipeline->layout->push_range_count == 1 &&
         dispatch->pipeline->layout->push_ranges[0].offset == 0 &&
         dispatch->pipeline->layout->push_ranges[0].size == 12 &&
         dispatch->pipeline->layout->push_ranges[0].stageFlags == VK_SHADER_STAGE_COMPUTE_BIT)) &&
       !v->pvtmem_size && !v->info.double_threadsize && v->info.max_reg + 1 <= 16 &&
       rd_shared_batch_resources(dispatch->pipeline))
      max_chunks = tiled_chunks;
   if (tiled_x2)
      max_chunks = MIN2(max_chunks, 4);
   if (rd_packed_quant_batch_resources(device, dispatch->pipeline) ||
       (rd_packed_attention_batch_resources(device, dispatch->pipeline) &&
        (v->shared_size == 8704 || v->shared_size == 256)))
      max_chunks = 1;
   struct rd_gpu_elapsed storage = {0};
   struct rd_gpu_elapsed *sample = NULL;
   const bool zero_base = !dispatch->base[0] && !dispatch->base[1] && !dispatch->base[2];
   if (zero_base && profile && !dispatch->indirect && !tiled_x2 && max_chunks == 8 &&
       fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
       v->local_size[0] == 16 && v->local_size[1] == 8 &&
       v->local_size[2] == 1 && v->has_barrier && v->loops == 4 &&
       v->shared_size == 16384 && !v->pvtmem_size &&
       !v->info.double_threadsize && v->info.max_reg + 1 <= 16 &&
       v->info.max_half_reg == -1 &&
       dispatch->pipeline->descriptor_count == 4 && v->instrlen == 27 &&
       dispatch->grid[0] == 4 && dispatch->grid[1] == 2 &&
       dispatch->grid[2] == 1 && tile[0] == 1 && tile[1] == 1 && tile[2] == 1) {
      const char *enabled = getenv("RADISH_GPU_ELAPSED");
      const char *profiling = getenv("RADISH_PROFILE");
      if (enabled && !strcmp(enabled, "1") &&
          profiling && !strcmp(profiling, "1") &&
          rd_gpu_elapsed_reserve(&storage.sample)) {
         sample = &storage;
         sample->dispatch = dispatch;
         sample->chunks = 0;
         sample->submit_count = device->submit_count;
         rd_gpu_elapsed_prepare(device, sample);
      }
   }
   if (!sample && zero_base && profile && !dispatch->indirect && !tiled_x2 &&
       max_chunks == 1 && fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
       v->local_size[0] == 16 && v->local_size[1] == 8 &&
       v->local_size[2] == 1 && !v->has_barrier && v->loops == 1 &&
       !v->shared_size && !v->pvtmem_size && !v->info.double_threadsize &&
       v->info.max_half_reg == -1 && ir3_shader_halfregs(v) <= 32 &&
       dispatch->grid[0] == 4 && dispatch->grid[1] == 2 &&
       dispatch->grid[2] == 1 && tile[0] == 4 && tile[1] == 2 && tile[2] == 1) {
      const char *enabled = getenv("RADISH_GPU_ELAPSED");
      const char *profiling = getenv("RADISH_PROFILE");
      const char *requested = getenv("RADISH_GPU_ELAPSED_CALIBRATION");
      const char *calibration = NULL;
      if (requested && !strcmp(requested, "mad") && v->instrlen == 8 &&
          v->info.max_reg == 15 && dispatch->pipeline->descriptor_count == 3)
         calibration = "mad";
      else if (requested && !strcmp(requested, "mad-unroll4") && v->instrlen == 12 &&
               v->info.max_reg == 15 && dispatch->pipeline->descriptor_count == 3)
         calibration = "mad-unroll4";
      else if (requested && !strcmp(requested, "copy") && v->instrlen == 3 &&
               v->info.max_reg == 3 && dispatch->pipeline->descriptor_count == 2)
         calibration = "copy";
      if (enabled && !strcmp(enabled, "1") &&
          profiling && !strcmp(profiling, "1") && calibration &&
          rd_gpu_elapsed_reserve(&storage.sample)) {
         sample = &storage;
         sample->dispatch = dispatch;
         sample->calibration = calibration;
         sample->chunks = 0;
         sample->submit_count = device->submit_count;
         rd_gpu_elapsed_prepare(device, sample);
      }
   }
   if (!sample && zero_base && profile && !dispatch->indirect && !tiled_x2 &&
       max_chunks == 1 && tiled_chunks == 8 &&
       fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
       v->local_size[0] == 16 && v->local_size[1] == 8 &&
       v->local_size[2] == 1 && v->has_barrier && v->loops == 4 &&
       v->shared_size == 16384 && !v->pvtmem_size &&
       !v->info.double_threadsize && v->info.max_reg == 15 &&
       v->info.max_half_reg == -1 &&
       dispatch->pipeline->descriptor_count == 4 && v->instrlen == 25 &&
       dispatch->grid[0] == 4 && dispatch->grid[1] == 2 &&
       dispatch->grid[2] == 1 && tile[0] == 1 && tile[1] == 1 && tile[2] == 1) {
      const char *enabled = getenv("RADISH_GPU_ELAPSED");
      const char *profiling = getenv("RADISH_PROFILE");
      const char *requested = getenv("RADISH_GPU_ELAPSED_CALIBRATION");
      if (enabled && !strcmp(enabled, "1") &&
          profiling && !strcmp(profiling, "1") &&
          requested && !strcmp(requested, "shared-hot")) {
         max_chunks = 8;
         if (rd_gpu_elapsed_reserve(&storage.sample)) {
            sample = &storage;
            sample->dispatch = dispatch;
            sample->calibration = "shared-hot";
            sample->chunks = 0;
            sample->submit_count = device->submit_count;
            rd_gpu_elapsed_prepare(device, sample);
         }
      }
   }
   if (!sample && zero_base && profile && !dispatch->indirect && !tiled_x2 &&
       max_chunks == 8 && fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
       v->local_size[0] == 16 && v->local_size[1] == 8 &&
       v->local_size[2] == 1 && v->has_barrier && v->loops == 4 &&
       v->shared_size == 16384 && !v->pvtmem_size &&
       !v->info.double_threadsize && v->info.max_reg == 15 &&
       v->info.max_half_reg == -1 &&
       dispatch->pipeline->descriptor_count == 4 && v->instrlen == 28 &&
       dispatch->grid[0] == 4 && dispatch->grid[1] == 2 &&
       dispatch->grid[2] == 1 && tile[0] == 1 && tile[1] == 1 && tile[2] == 1) {
      const char *enabled = getenv("RADISH_GPU_ELAPSED");
      const char *profiling = getenv("RADISH_PROFILE");
      const char *requested = getenv("RADISH_GPU_ELAPSED_CALIBRATION");
      if (enabled && !strcmp(enabled, "1") &&
          profiling && !strcmp(profiling, "1") &&
          requested && !strcmp(requested, "packed-a") &&
          rd_gpu_elapsed_reserve(&storage.sample)) {
         sample = &storage;
         sample->dispatch = dispatch;
         sample->calibration = "packed-a";
         sample->chunks = 0;
         sample->submit_count = device->submit_count;
         rd_gpu_elapsed_prepare(device, sample);
      }
   }
   struct fd_submit *submit = NULL;
   struct fd_ringbuffer *ring = NULL;
   static unsigned diagnostic_dispatches;
   const bool diagnostics = debug_get_option_deferred_resource_diagnostics() &&
      p_atomic_inc_return(&diagnostic_dispatches) <= 4096;
   const uint64_t first_submit = device->submit_count;
   if (diagnostics) {
      fprintf(stderr, "RADISH_DISPATCH_BEGIN native=%u grid=%u,%u,%u tile=%u,%u,%u batch=%u packed=%u local_memory=%u\n",
         v->instrlen, dispatch->grid[0], dispatch->grid[1], dispatch->grid[2],
         tile[0], tile[1], tile[2], max_chunks, dispatch->pipeline->packed_1d_barrier,
         dispatch->pipeline->batch_local_memory);
      fflush(stderr);
   }
   unsigned chunks = 0;
   uint32_t *initial_ring_start = NULL;
   uint32_t base[3];
   for (base[2] = 0; base[2] < dispatch->grid[2]; base[2] += tile[2]) {
      for (base[1] = 0; base[1] < dispatch->grid[1]; base[1] += tile[1]) {
         for (base[0] = 0; base[0] < dispatch->grid[0]; base[0] += tile[0]) {
            if (!submit) {
               submit = fd_submit_new(device->pipe);
               if (!submit) {
                  rd_gpu_elapsed_finish(device, sample,
                     VK_ERROR_OUT_OF_HOST_MEMORY, 0, 0);
                  rd_gpu_elapsed_release(sample);
                  return VK_ERROR_OUT_OF_HOST_MEMORY;
               }
               ring = fd_submit_new_ringbuffer(submit, 0,
                  FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
               if (!ring) {
                  fd_submit_del(submit);
                  rd_gpu_elapsed_finish(device, sample,
                     VK_ERROR_OUT_OF_HOST_MEMORY, 0, 0);
                  rd_gpu_elapsed_release(sample);
                  return VK_ERROR_OUT_OF_HOST_MEMORY;
               }
            }
            if (!chunks)
               initial_ring_start = ring->start;
            uint32_t grid[3];
            for (unsigned i = 0; i < 3; i++)
               grid[i] = MIN2(tile[i], dispatch->grid[i] - base[i]);
            rd_emit_dispatch_chunk(device, ring, dispatch, grid, base,
                                   chunks == 0, sample);
            if (profile)
               profile->chunks++;
            if (sample)
               sample->chunks++;
            if (++chunks == max_chunks) {
               rd_flush(device, ring);
               if (sample && sample->bo) {
                  rd_gpu_elapsed_emit(ring, sample->bo, 16);
                  OUT_WFI5(ring);
               }
               VkResult result = rd_finish_dispatch_submit(device, submit, ring, profile,
                  sample, window, initial_ring_start, chunks, false,
                  rd_compute_tail_batch(tail_fence, base, grid, dispatch->grid));
               rd_gpu_elapsed_release(sample);
               sample = NULL;
               submit = NULL;
               ring = NULL;
               chunks = 0;
               if (result != VK_SUCCESS)
                  return result;
            }
         }
      }
   }
   if (submit) {
      rd_flush(device, ring);
      /* A short tail has not reached the full-batch stop-timestamp path. */
      if (sample && sample->bo) {
         rd_gpu_elapsed_emit(ring, sample->bo, 16);
         OUT_WFI5(ring);
      }
      VkResult result = rd_finish_dispatch_submit(device, submit, ring, profile, sample,
                                                    window, initial_ring_start, chunks, false,
                                                    tail_fence);
      rd_gpu_elapsed_release(sample);
      if (diagnostics) {
         fprintf(stderr, "RADISH_DISPATCH_END native=%u result=%d submits=%" PRIu64 "\n",
            v->instrlen, result, device->submit_count - first_submit);
         fflush(stderr);
      }
      return result;
   }
   rd_gpu_elapsed_release(sample);
   if (diagnostics) {
      fprintf(stderr, "RADISH_DISPATCH_END native=%u result=0 submits=%" PRIu64 "\n",
         v->instrlen, device->submit_count - first_submit);
      fflush(stderr);
   }
   return VK_SUCCESS;
}

static nir_shader *
rd_image_copy_shader(struct rd_device *device)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
      ir3_get_compiler_options(device->compiler), "radish-image-copy");
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *src_index = nir_vulkan_resource_index(&b, 2, 32, zero,
      .desc_set = 0, .binding = 0, .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *dst_index = nir_vulkan_resource_index(&b, 2, 32, zero,
      .desc_set = 0, .binding = 1, .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *src = nir_load_vulkan_descriptor(&b, 2, 32, src_index,
      .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *dst = nir_load_vulkan_descriptor(&b, 2, 32, dst_index,
      .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *parameters = nir_load_push_constant(&b, 4, 32, zero, .base = 0, .range = 16);
   nir_def *tail = nir_load_push_constant(&b, 3, 32, zero, .base = 16, .range = 12);
   nir_def *id = nir_load_global_invocation_id(&b, 32);
   nir_def *x = nir_ishl_imm(&b, nir_channel(&b, id, 0), 2);
   nir_def *y = nir_channel(&b, id, 1);
   nir_def *z = nir_channel(&b, id, 2);
   nir_push_if(&b, nir_ult(&b, x, nir_channel(&b, parameters, 0)));
   nir_def *byte = nir_ishl_imm(&b, x, 2);
   nir_def *src_offset = nir_iadd(&b, byte, nir_channel(&b, tail, 1));
   src_offset = nir_iadd(&b, src_offset, nir_imul(&b, y, nir_channel(&b, parameters, 1)));
   src_offset = nir_iadd(&b, src_offset, nir_imul(&b, z, nir_channel(&b, parameters, 3)));
   nir_def *dst_offset = nir_iadd(&b, byte, nir_channel(&b, tail, 2));
   dst_offset = nir_iadd(&b, dst_offset, nir_imul(&b, y, nir_channel(&b, parameters, 2)));
   dst_offset = nir_iadd(&b, dst_offset, nir_imul(&b, z, nir_channel(&b, tail, 0)));
   nir_push_if(&b, nir_uge(&b, nir_channel(&b, parameters, 0), nir_iadd_imm(&b, x, 4)));
   nir_def *value = nir_load_ssbo(&b, 4, 32, nir_channel(&b, src, 0), src_offset,
      .access = ACCESS_NON_WRITEABLE, .align_mul = 4);
   nir_store_ssbo(&b, value, nir_channel(&b, dst, 0), dst_offset,
      .access = ACCESS_NON_READABLE, .align_mul = 4, .write_mask = 0xf);
   nir_push_else(&b, NULL);
   for (unsigned i = 0; i < 3; i++) {
      nir_push_if(&b, nir_ult(&b, nir_iadd_imm(&b, x, i), nir_channel(&b, parameters, 0)));
      nir_def *part = nir_load_ssbo(&b, 1, 32, nir_channel(&b, src, 0),
         nir_iadd_imm(&b, src_offset, i * 4), .access = ACCESS_NON_WRITEABLE, .align_mul = 4);
      nir_store_ssbo(&b, part, nir_channel(&b, dst, 0), nir_iadd_imm(&b, dst_offset, i * 4),
         .access = ACCESS_NON_READABLE, .align_mul = 4, .write_mask = 1);
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);
   nir_pop_if(&b, NULL);
   return b.shader;
}

static nir_shader *
rd_buffer_fill_shader(struct rd_device *device)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
      ir3_get_compiler_options(device->compiler), "radish-buffer-fill");
   b.shader->info.workgroup_size[0] = 64;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *index = nir_vulkan_resource_index(&b, 2, 32, zero,
      .desc_set = 0, .binding = 0, .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *dst = nir_load_vulkan_descriptor(&b, 2, 32, index,
      .desc_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   nir_def *parameters = nir_load_push_constant(&b, 3, 32, zero, .base = 0, .range = 12);
   nir_def *id = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
   nir_def *x = nir_ishl_imm(&b, id, 2);
   nir_def *words = nir_channel(&b, parameters, 0);
   nir_def *value = nir_channel(&b, parameters, 2);
   nir_def *offset = nir_iadd(&b, nir_ishl_imm(&b, x, 2), nir_channel(&b, parameters, 1));
   nir_push_if(&b, nir_ult(&b, x, words));
   nir_push_if(&b, nir_uge(&b, words, nir_iadd_imm(&b, x, 4)));
   nir_store_ssbo(&b, nir_vec4(&b, value, value, value, value),
      nir_channel(&b, dst, 0), offset,
      .access = ACCESS_NON_READABLE, .align_mul = 4, .write_mask = 0xf);
   nir_push_else(&b, NULL);
   for (unsigned i = 0; i < 3; i++) {
      nir_push_if(&b, nir_ult(&b, nir_iadd_imm(&b, x, i), words));
      nir_store_ssbo(&b, value, nir_channel(&b, dst, 0), nir_iadd_imm(&b, offset, i * 4),
         .access = ACCESS_NON_READABLE, .align_mul = 4, .write_mask = 1);
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);
   nir_pop_if(&b, NULL);
   return b.shader;
}

static VkResult
rd_transfer_pipeline(struct rd_device *device, bool fill, struct rd_pipeline **out)
{
   simple_mtx_lock(&device->meta_mutex);
   VkResult result = VK_SUCCESS;
   struct rd_pipeline **cached = fill ? &device->buffer_fill_pipeline : &device->image_copy_pipeline;
   if (!*cached) {
      VkDescriptorSetLayoutBinding bindings[2] = {
         { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
           .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
         { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
           .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
      };
      VkDescriptorSetLayoutCreateInfo set_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = fill ? 1 : 2, .pBindings = bindings };
      VkDevice handle = rd_device_to_handle(device);
      VkDescriptorSetLayout set = VK_NULL_HANDLE;
      VkPipelineLayout layout = VK_NULL_HANDLE;
      result = device->vk.dispatch_table.CreateDescriptorSetLayout(handle, &set_info, NULL, &set);
      if (result == VK_SUCCESS) {
         VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, fill ? 12 : 28 };
         VkPipelineLayoutCreateInfo layout_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &set,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
         result = device->vk.dispatch_table.CreatePipelineLayout(handle, &layout_info, NULL, &layout);
      }
      if (result == VK_SUCCESS) {
         VkPipelineShaderStageNirCreateInfoMESA nir_info = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
            .nir = fill ? rd_buffer_fill_shader(device) : rd_image_copy_shader(device) };
         VkComputePipelineCreateInfo pipeline_info = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
               .pNext = &nir_info, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main" },
            .layout = layout };
         VkPipeline pipeline;
         result = device->vk.dispatch_table.CreateComputePipelines(handle, VK_NULL_HANDLE, 1,
            &pipeline_info, NULL, &pipeline);
         if (result == VK_SUCCESS)
            *cached = rd_pipeline_from_handle(pipeline);
         ralloc_free(nir_info.nir);
      }
      if (layout)
         device->vk.dispatch_table.DestroyPipelineLayout(handle, layout, NULL);
      if (set)
         device->vk.dispatch_table.DestroyDescriptorSetLayout(handle, set, NULL);
   }
   *out = *cached;
   simple_mtx_unlock(&device->meta_mutex);
   return result;
}

static VkResult
rd_emit_gpu_copy(struct rd_device *device, struct fd_ringbuffer *ring,
                       const struct rd_image_transfer *transfer,
                       struct rd_memory *src, struct rd_memory *dst,
                       VkDeviceSize src_offset, VkDeviceSize dst_offset)
{
   struct rd_pipeline *pipeline;
   VkResult result = rd_transfer_pipeline(device, false, &pipeline);
   if (result != VK_SUCCESS)
      return result;
   if (pipeline->resource_count != 2 || pipeline->descriptor_count != 2 ||
       pipeline->buffer_count != 2 || pipeline->used_descriptors != UINT64_C(3) ||
       pipeline->variant->num_ssbos != 2 || pipeline->variant->has_barrier ||
       pipeline->variant->local_size[0] != 64 || pipeline->variant->local_size[1] != 1 ||
       pipeline->variant->local_size[2] != 1)
      return VK_ERROR_UNKNOWN;
   VkDeviceSize src_base = src_offset & ~15ull;
   VkDeviceSize dst_base = dst_offset & ~15ull;
   struct rd_buffer buffers[2] = {
      { .vk.size = src->vk.size - src_base, .memory = src, .offset = src_base },
      { .vk.size = dst->vk.size - dst_base, .memory = dst, .offset = dst_base },
   };
   struct rd_dispatch dispatch = {
      .pipeline = pipeline,
      .grid = { DIV_ROUND_UP(transfer->row_bytes / 4, 256), transfer->rows, transfer->slices },
      .push = { transfer->row_bytes / 4, transfer->src_row_pitch, transfer->dst_row_pitch,
         transfer->src_slice_pitch, transfer->dst_slice_pitch, src_offset - src_base, dst_offset - dst_base },
   };
   for (unsigned i = 0; i < pipeline->resource_count; i++) {
      unsigned binding = pipeline->resources[i].binding;
      if (binding > 1)
         return VK_ERROR_UNKNOWN;
      dispatch.descriptors[i] = (struct rd_descriptor) {
         .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .buffer = &buffers[binding],
         .range = buffers[binding].vk.size };
   }
   if ((transfer->src_image || transfer->dst_image) &&
       debug_get_option_gpu_image_copy_debug())
      fprintf(stderr, "RADISH_GPU_IMAGE_COPY bytes=%" PRIu64 " rows=%u slices=%u groups=%u,%u,%u direction=%s\n",
              (uint64_t)transfer->row_bytes * transfer->rows * transfer->slices,
              transfer->rows, transfer->slices, dispatch.grid[0], dispatch.grid[1], dispatch.grid[2],
              transfer->src_buffer ? "buffer-to-image" : "image-to-buffer");
   const uint32_t base[3] = {0};
   rd_emit_dispatch_chunk(device, ring, &dispatch, dispatch.grid, base, true, NULL);
   rd_flush(device, ring);
   return VK_SUCCESS;
}

VkResult
rd_execute_gpu_image_copy(struct rd_device *device, const struct rd_image_transfer *transfer,
                           struct rd_memory *src, struct rd_memory *dst,
                           VkDeviceSize src_offset, VkDeviceSize dst_offset,
                           struct rd_submit_window *window)
{
   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   uint32_t *initial_ring_start = ring->start;
   VkResult result = rd_emit_gpu_copy(device, ring, transfer, src, dst, src_offset, dst_offset);
   if (result != VK_SUCCESS) {
      fd_ringbuffer_del(ring);
      fd_submit_del(submit);
      return result;
   }
   return rd_finish_window_submit(device, submit, ring, window, initial_ring_start, false);
}

static unsigned
rd_image_copy_batch_count(struct rd_device *device, const struct rd_command *first,
                          const struct rd_command *end)
{
   unsigned limit = CLAMP(debug_get_num_option("RADISH_GPU_IMAGE_COPY_BATCH", 8), 1, 8);
   struct fd_bo *bos[8];
   unsigned count = 0, bo_count = 0;
   for (const struct rd_command *command = first; command < end && count < limit; command++) {
      if (command->type != RD_CMD_IMAGE_COPY ||
          !rd_image_copy_gpu_supported(device, &command->image_transfer, true))
         break;
      const struct rd_image_transfer *copy = &command->image_transfer;
      struct fd_bo *used[2];
      rd_image_copy_bos(copy, used);
      for (unsigned i = 0; i < ARRAY_SIZE(used); i++) {
         bool found = false;
         for (unsigned j = 0; j < bo_count; j++)
            found |= bos[j] == used[i];
         if (found)
            continue;
         if (bo_count == ARRAY_SIZE(bos))
            return count;
         bos[bo_count++] = used[i];
      }
      count++;
   }
   return count;
}

static VkResult
rd_execute_gpu_image_copy_batch(struct rd_device *device, const struct rd_command *commands,
                                unsigned count, struct rd_submit_window *window)
{
   assert(count > 0 && count <= 8);
   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   uint32_t *initial_ring_start = ring->start;
   uint64_t bytes = 0;
   for (unsigned i = 0; i < count; i++) {
      const struct rd_image_transfer *copy = &commands[i].image_transfer;
      struct rd_memory *src, *dst;
      VkDeviceSize src_offset, dst_offset, src_size, dst_size;
      VkResult result = VK_ERROR_UNKNOWN;
      if (rd_image_copy_gpu_supported(device, copy, true) &&
          rd_image_copy_side(copy, true, &src, &src_offset, &src_size) &&
          rd_image_copy_side(copy, false, &dst, &dst_offset, &dst_size))
         result = rd_emit_gpu_copy(device, ring, copy, src, dst,
                                  src_offset + copy->src_offset, dst_offset + copy->dst_offset);
      if (result != VK_SUCCESS) {
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
         return result;
      }
      bytes += copy->row_bytes * copy->rows * copy->slices;
   }
   if (debug_get_option_gpu_image_copy_debug())
      fprintf(stderr, "RADISH_GPU_IMAGE_COPY_BATCH copies=%u bytes=%" PRIu64 "\n", count, bytes);
   return rd_finish_dispatch_submit(device, submit, ring, NULL, NULL, window,
                                     initial_ring_start, count, false, false);
}

static VkResult
rd_emit_gpu_fill(struct rd_device *device, struct fd_ringbuffer *ring,
                  struct rd_memory *memory, VkDeviceSize offset, uint32_t bytes, uint32_t value)
{
   struct rd_pipeline *pipeline;
   VkResult result = rd_transfer_pipeline(device, true, &pipeline);
   if (result != VK_SUCCESS)
      return result;
   if (pipeline->resource_count != 1 || pipeline->descriptor_count != 1 ||
       pipeline->buffer_count != 1 || pipeline->used_descriptors != UINT64_C(1) ||
       pipeline->resources[0].binding != 0 || pipeline->variant->num_ssbos != 1 ||
       pipeline->variant->has_barrier || pipeline->variant->local_size[0] != 64 ||
       pipeline->variant->local_size[1] != 1 || pipeline->variant->local_size[2] != 1)
      return VK_ERROR_UNKNOWN;
   VkDeviceSize base = offset & ~15ull;
   struct rd_buffer buffer = { .vk.size = memory->vk.size - base, .memory = memory, .offset = base };
   struct rd_dispatch dispatch = {
      .pipeline = pipeline,
      .grid = { DIV_ROUND_UP(bytes / 4, 256), 1, 1 },
      .push = { bytes / 4, offset - base, value },
      .descriptors = { { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                        .buffer = &buffer, .range = buffer.vk.size } },
   };
   const uint32_t group_base[3] = {0};
   rd_emit_dispatch_chunk(device, ring, &dispatch, dispatch.grid, group_base, true, NULL);
   rd_flush(device, ring);
   return VK_SUCCESS;
}

static unsigned
rd_transfer_batch_count(const struct rd_command *first, const struct rd_command *end)
{
   struct fd_bo *bos[8];
   unsigned count = 0, bo_count = 0, dwords = 0;
   for (const struct rd_command *command = first; command < end && count < 8; command++) {
      const struct rd_transfer *transfer = &command->transfer;
      if (command->type < RD_CMD_COPY || command->type > RD_CMD_UPDATE ||
          !rd_transfer_gpu_supported(command->type, transfer) || !transfer->size ||
          (command->type != RD_CMD_UPDATE && transfer->size >= 16384))
         break;
      uint64_t words = command->type == RD_CMD_COPY ? transfer->size / 4 * 6 :
                                                     transfer->size / 4 + 4;
      words += 32;
      if (words > 6000 - dwords)
         break;
      struct fd_bo *used[] = {transfer->dst->memory->bo,
         command->type == RD_CMD_COPY ? transfer->src->memory->bo : NULL};
      for (unsigned i = 0; i < ARRAY_SIZE(used); i++) {
         bool found = !used[i];
         for (unsigned j = 0; j < bo_count; j++)
            found |= bos[j] == used[i];
         if (found)
            continue;
         if (bo_count == ARRAY_SIZE(bos))
            return count;
         bos[bo_count++] = used[i];
      }
      dwords += words;
      count++;
   }
   return count;
}

static VkResult
rd_execute_transfer_batch(struct rd_device *device, const struct rd_command *commands,
                          unsigned count, struct rd_submit_window *window)
{
   assert(count > 1 && count <= 8);
   struct fd_submit *submit = fd_submit_new(device->pipe);
   if (!submit)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
      FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
   if (!ring) {
      fd_submit_del(submit);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   uint32_t *initial_ring_start = ring->start;
   uint64_t bytes = 0;
   for (unsigned i = 0; i < count; i++) {
      const struct rd_command *command = &commands[i];
      const struct rd_transfer *transfer = &command->transfer;
      VkDeviceSize dst_offset = transfer->dst->offset + transfer->dst_offset;
      if (command->type == RD_CMD_COPY) {
         VkDeviceSize src_offset = transfer->src->offset + transfer->src_offset;
         for (uint32_t j = 0; j < transfer->size; j += 4) {
            OUT_PKT7(ring, CP_MEM_TO_MEM, 5);
            OUT_RING(ring, 0);
            OUT_RELOC(ring, transfer->dst->memory->bo, dst_offset + j, 0, 0);
            OUT_RELOC(ring, transfer->src->memory->bo, src_offset + j, 0, 0);
         }
      } else {
         OUT_PKT7(ring, CP_MEM_WRITE, 2 + transfer->size / 4);
         OUT_RELOC(ring, transfer->dst->memory->bo, dst_offset, 0, 0);
         for (uint32_t j = 0; j < transfer->size; j += 4)
            OUT_RING(ring, command->type == RD_CMD_FILL ? transfer->value :
               ((const uint32_t *)transfer->data)[j / 4]);
      }
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      rd_flush(device, ring);
      bytes += transfer->size;
   }
   if (debug_get_option_gpu_buffer_transfer_debug())
      fprintf(stderr, "RADISH_BUFFER_TRANSFER_BATCH commands=%u bytes=%" PRIu64 "\n", count, bytes);
   return rd_finish_dispatch_submit(device, submit, ring, NULL, NULL, window,
                                     initial_ring_start, count, false, false);
}

static bool
rd_transfer_compute_supported(struct rd_device *device, enum rd_command_type type,
                               const struct rd_transfer *transfer)
{
   if (type == RD_CMD_UPDATE || transfer->size < 16384 ||
       fd_device_version(device->fd) < FD_VERSION_SOFTPIN ||
       !debug_get_option_gpu_buffer_transfer())
      return false;
   if (type == RD_CMD_COPY && transfer->src->memory->bo == transfer->dst->memory->bo) {
      VkDeviceSize src = transfer->src->offset + transfer->src_offset;
      VkDeviceSize dst = transfer->dst->offset + transfer->dst_offset;
      if (src < dst + transfer->size && dst < src + transfer->size)
         return false;
   }
   return true;
}

static VkResult
rd_execute_gpu_buffer_transfer(struct rd_device *device, enum rd_command_type type,
                                const struct rd_transfer *transfer,
                                struct rd_submit_profile *profile,
                                struct rd_submit_window *window)
{
   for (VkDeviceSize done = 0; done < transfer->size;) {
      uint32_t bytes = MIN2(transfer->size - done, 4 * 1024 * 1024);
      struct fd_submit *submit = fd_submit_new(device->pipe);
      if (!submit)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
         FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
      if (!ring) {
         fd_submit_del(submit);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      uint32_t *initial_ring_start = ring->start;
      struct rd_buffer *dst = transfer->dst;
      VkDeviceSize dst_offset = dst->offset + transfer->dst_offset + done;
      VkResult result;
      if (type == RD_CMD_COPY) {
         const struct rd_image_transfer layout = { .row_bytes = bytes, .rows = 1, .slices = 1 };
         struct rd_buffer *src = transfer->src;
         result = rd_emit_gpu_copy(device, ring, &layout, src->memory, dst->memory,
            src->offset + transfer->src_offset + done, dst_offset);
      } else {
         result = rd_emit_gpu_fill(device, ring, dst->memory, dst_offset, bytes, transfer->value);
      }
      if (result != VK_SUCCESS) {
         fd_ringbuffer_del(ring);
         fd_submit_del(submit);
         return result;
      }
      if (profile)
         profile->chunks++;
      result = rd_finish_dispatch_submit(device, submit, ring, profile, NULL, window,
                                         initial_ring_start, 1, false, false);
      if (result != VK_SUCCESS)
         return result;
      done += bytes;
   }
   return VK_SUCCESS;
}

static VkResult
rd_execute_transfer(struct rd_device *device, enum rd_command_type type,
                      const struct rd_transfer *transfer,
                      struct rd_submit_profile *profile,
                      struct rd_submit_window *window)
{
   if (!rd_transfer_valid(type, transfer))
      return VK_ERROR_UNKNOWN;
   if (!transfer->size)
      return VK_SUCCESS;
   bool debug = debug_get_option_gpu_buffer_transfer_debug();
   uint64_t first_submit = device->submit_count;
   if (!rd_transfer_gpu_supported(type, transfer)) {
      if (type != RD_CMD_COPY)
         return VK_ERROR_UNKNOWN;
      struct fd_bo *src = transfer->src->memory->bo;
      struct fd_bo *dst = transfer->dst->memory->bo;
      if (src == dst) {
         if (fd_bo_cpu_prep(src, device->pipe, FD_BO_PREP_READ | FD_BO_PREP_WRITE))
            return VK_ERROR_DEVICE_LOST;
      } else if (fd_bo_cpu_prep(src, device->pipe, FD_BO_PREP_READ) ||
                 fd_bo_cpu_prep(dst, device->pipe, FD_BO_PREP_WRITE)) {
         return VK_ERROR_DEVICE_LOST;
      }
      void *src_map = fd_bo_map(src);
      void *dst_map = fd_bo_map(dst);
      if (!src_map || !dst_map)
         return VK_ERROR_MEMORY_MAP_FAILED;
      const uint8_t *src_data = (uint8_t *)src_map + transfer->src->offset + transfer->src_offset;
      uint8_t *dst_data = (uint8_t *)dst_map + transfer->dst->offset + transfer->dst_offset;
      if (transfer->src->memory->cached)
         util_flush_inval_range((void *)src_data, transfer->size);
      __sync_synchronize();
      memmove(dst_data, src_data, transfer->size);
      if (transfer->dst->memory->cached)
         util_flush_range(dst_data, transfer->size);
      __sync_synchronize();
      if (debug)
         fprintf(stderr, "RADISH_BUFFER_TRANSFER type=%u path=cpu bytes=%" PRIu64 " submits=0 result=0\n",
                 type, (uint64_t)transfer->size);
      return VK_SUCCESS;
   }
   if (rd_transfer_compute_supported(device, type, transfer)) {
      VkResult result = rd_execute_gpu_buffer_transfer(device, type, transfer, profile, window);
      if (debug)
         fprintf(stderr, "RADISH_BUFFER_TRANSFER type=%u path=compute bytes=%" PRIu64
                 " submits=%" PRIu64 " result=%d\n",
                 type, (uint64_t)transfer->size, device->submit_count - first_submit, result);
      return result;
   }
   for (VkDeviceSize done = 0; done < transfer->size;) {
      unsigned bytes = MIN2(transfer->size - done, type == RD_CMD_COPY ? 4096 : 16384);
      struct fd_submit *submit = fd_submit_new(device->pipe);
      if (!submit)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      struct fd_ringbuffer *ring = fd_submit_new_ringbuffer(submit, 0,
         FD_RINGBUFFER_PRIMARY | FD_RINGBUFFER_GROWABLE);
      if (!ring) {
         fd_submit_del(submit);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      uint32_t *initial_ring_start = ring->start;
      rd_trace_submit_begin(device, ring);
      struct rd_buffer *dst = transfer->dst;
      unsigned dst_offset = dst->offset + transfer->dst_offset + done;
      if (type == RD_CMD_COPY) {
         struct rd_buffer *src = transfer->src;
         unsigned src_offset = src->offset + transfer->src_offset + done;
         for (unsigned i = 0; i < bytes; i += 4) {
            OUT_PKT7(ring, CP_MEM_TO_MEM, 5);
            OUT_RING(ring, 0);
            OUT_RELOC(ring, dst->memory->bo, dst_offset + i, 0, 0);
            OUT_RELOC(ring, src->memory->bo, src_offset + i, 0, 0);
         }
      } else {
         OUT_PKT7(ring, CP_MEM_WRITE, 2 + bytes / 4);
         OUT_RELOC(ring, dst->memory->bo, dst_offset, 0, 0);
         for (unsigned i = 0; i < bytes; i += 4)
            OUT_RING(ring, type == RD_CMD_FILL ? transfer->value :
               ((const uint32_t *)transfer->data)[(done + i) / 4]);
      }
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      rd_flush(device, ring);
      VkResult result = window ?
         rd_finish_window_submit(device, submit, ring, window, initial_ring_start, false) :
         rd_finish_submit(device, submit, ring, profile, NULL);
      if (result != VK_SUCCESS)
         return result;
      done += bytes;
   }
   if (debug)
      fprintf(stderr, "RADISH_BUFFER_TRANSFER type=%u path=cp bytes=%" PRIu64
              " submits=%" PRIu64 " result=0\n",
              type, (uint64_t)transfer->size, device->submit_count - first_submit);
   return VK_SUCCESS;
}

static VkResult
rd_resolve_indirect(struct rd_device *device, struct rd_dispatch *dispatch)
{
   struct rd_buffer *buffer = dispatch->indirect;
   if (!buffer || !buffer->memory ||
       dispatch->indirect_offset > buffer->vk.size ||
       sizeof(VkDispatchIndirectCommand) > buffer->vk.size - dispatch->indirect_offset)
      return VK_ERROR_UNKNOWN;
   struct fd_bo *bo = buffer->memory->bo;
   if (fd_bo_cpu_prep(bo, device->pipe, FD_BO_PREP_READ))
      return VK_ERROR_DEVICE_LOST;
   const uint8_t *map = fd_bo_map(bo);
   if (!map)
      return VK_ERROR_MEMORY_MAP_FAILED;
   const uint8_t *indirect = map + buffer->offset + dispatch->indirect_offset;
   if (buffer->memory->cached)
      util_flush_inval_range((void *)indirect, sizeof(VkDispatchIndirectCommand));
   __sync_synchronize();
   VkDispatchIndirectCommand args;
   memcpy(&args, indirect, sizeof(args));
   dispatch->grid[0] = args.x;
   dispatch->grid[1] = args.y;
   dispatch->grid[2] = args.z;
   return VK_SUCCESS;
}

static VkResult
rd_queue_fail(struct vk_queue *queue)
{
   struct rd_device *device = container_of(queue->base.device,
                                            struct rd_device, vk);
   rd_queue_drain_pending(device);
   if (device->submit_in_fence_fd >= 0) {
      close(device->submit_in_fence_fd);
      device->submit_in_fence_fd = -1;
   }
   VkResult result = vk_queue_set_lost(queue, "Radish execution or synchronization failed");
   rd_wake_device_waiters(queue->base.device);
   return result;
}

/* Preflight must reject the same descriptor errors as execution, but it
 * doesn't need to copy the descriptors or materialize the dispatch state. */
static bool
rd_resolve_dispatch_descriptors(const struct rd_dispatch_record *record,
                                struct rd_descriptor *descriptors)
{
   const struct rd_pipeline *pipeline = record->pipeline;
   if (!pipeline || pipeline->resource_count > RD_MAX_ACTIVE_RESOURCES ||
       pipeline->descriptor_count > RD_MAX_ACTIVE_RESOURCES)
      return false;
   for (uint32_t i = 0; i < pipeline->resource_count; i++) {
      if (!(pipeline->used_descriptors & (UINT64_C(1) << i)))
         continue;
      const struct rd_nir_resource_binding *resource = &pipeline->resources[i];
      const struct rd_descriptor_set *set = resource->descriptor_set < RD_MAX_SETS ?
         record->sets[resource->descriptor_set] : NULL;
      if (!set || resource->logical_slot >= set->layout->descriptor_count)
         return false;
      const struct rd_descriptor *descriptor = &set->descriptors[resource->logical_slot];
      const bool dynamic = descriptor->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                           descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
      if (dynamic && !rd_descriptor_dynamic_offset_valid(descriptor, record->dynamic_offsets[i]))
         return false;
      if (descriptors) {
         descriptors[i] = *descriptor;
         if (dynamic)
            descriptors[i].offset += record->dynamic_offsets[i];
      }
   }
   return true;
}

static bool
rd_window_dispatch_supported(struct rd_device *device, const struct rd_dispatch_record *record)
{
   bool pipeline_ok = record->indirect ?
      rd_native_indirect_supported(device, record->pipeline, record->indirect,
                                    record->indirect_offset) :
      rd_window_pipeline(device, record->pipeline, false);
   return pipeline_ok && rd_resolve_dispatch_descriptors(record, NULL);
}

static VkResult
rd_resolve_dispatch(const struct rd_dispatch_record *record,
                    struct rd_dispatch *dispatch)
{
   *dispatch = (struct rd_dispatch) {
      .pipeline = record->pipeline,
      .indirect = record->indirect,
      .indirect_offset = record->indirect_offset,
   };
   memcpy(dispatch->push, record->push, sizeof(dispatch->push));
   memcpy(dispatch->grid, record->grid, sizeof(dispatch->grid));
   memcpy(dispatch->base, record->base, sizeof(dispatch->base));
   return rd_resolve_dispatch_descriptors(record, dispatch->descriptors) ?
      VK_SUCCESS : VK_ERROR_UNKNOWN;
}

static bool
rd_find_compute_tail(struct rd_device *device, const struct vk_queue_submit *submit,
                     const struct rd_command **last_work, uint32_t *last_work_buffer)
{
   if (vk_queue_submit_has_bind(submit))
      return false;
   for (uint32_t i = submit->command_buffer_count; i > 0; i--) {
      const struct rd_command_buffer *command = container_of(submit->command_buffers[i - 1],
         struct rd_command_buffer, vk);
      const struct rd_command *commands = util_dynarray_begin(&command->commands);
      unsigned count = util_dynarray_num_elements(&command->commands, struct rd_command);
      while (count && commands[count - 1].type == RD_CMD_BARRIER)
         count--;
      if (!count)
         continue;

      const struct rd_command *tail = &commands[count - 1];
      if (tail->type != RD_CMD_DISPATCH ||
          !tail->dispatch.grid[0] || !tail->dispatch.grid[1] || !tail->dispatch.grid[2])
         return false;
      if (!rd_window_dispatch_supported(device, &tail->dispatch))
         return false;
      for (uint32_t s = 0; s < submit->signal_count; s++) {
         const struct vk_sync_signal *signal = &submit->signals[s];
         if (!rd_sync_value_supported(device, signal->sync, signal->signal_value, false))
            return false;
      }
      *last_work = tail;
      *last_work_buffer = i - 1;
      return true;
   }
   return false;
}

VkResult
rd_queue_submit(struct vk_queue *queue, struct vk_queue_submit *submit)
{
   struct rd_device *device = container_of(queue->base.device, struct rd_device, vk);
   device->publish_signal_fence = false;
   bool diag = debug_get_option_submit_diag();
   device->vk_submit_id++;
   if (diag) {
      memset(&device->diag, 0, sizeof(device->diag));
      device->diag.id = device->vk_submit_id;
      device->diag.seq_before = device->submit_count;
   }
   bool profile = debug_get_bool_option("RADISH_PROFILE", false);
   struct rd_submit_window *window = &device->submit_window;
   bool deferred = !profile && debug_get_option_batch_chunks() == 8;
   bool async_requested = debug_get_bool_option("RADISH_ASYNC_QUEUE_SYNC", false);
   bool small_copies = async_requested && !profile && !device->trace &&
      debug_get_bool_option("RADISH_GPU_IMAGE_COPY_SMALL", true);
   const struct rd_command *last_work = NULL;
   uint32_t last_work_buffer = 0;
   bool commands_supported = async_requested &&
      rd_async_queue_submit_supported(device, submit, small_copies,
                                      &last_work, &last_work_buffer);
   bool syncs_supported = async_requested && rd_async_syncs_supported(device, submit);
   bool async = async_requested && !profile && !device->trace && commands_supported &&
      syncs_supported && device->submit_in_fence_fd < 0;
   bool softpin = fd_dev_gpu_id(fd_pipe_dev_id(device->pipe)) == 506 &&
                  fd_device_version(device->fd) >= FD_VERSION_SOFTPIN;
   device->publish_signal_fence = !async &&
      rd_publish_signal_fences(async_requested, profile, device->trace != NULL,
                               softpin, submit->signal_count);
   bool async_debug = debug_get_option_async_queue_sync_debug();
   if (async_requested && async_debug && !async)
      fprintf(stderr, "RADISH_ASYNC_SYNC_SKIP profile=%u trace=%u commands=%u syncs=%u pending-fd=%u waits=%u signals=%u\n",
              profile, device->trace != NULL, commands_supported, syncs_supported,
              device->submit_in_fence_fd >= 0, submit->wait_count, submit->signal_count);
   if (async) {
      int wait_fd = -1;
      bool measure_export = diag && submit->wait_count;
      int64_t start = measure_export ? os_time_get_nano() : 0;
      VkResult export_result = rd_export_waits(device, submit, &wait_fd);
      if (measure_export) {
         device->diag.wait_export_ns = os_time_get_nano() - start;
         device->diag.wait_export_result = export_result;
      }
      if (export_result == VK_SUCCESS)
         device->submit_in_fence_fd = wait_fd;
      else
         async = false;
   }
   small_copies &= async;
   if (async && async_debug)
      fprintf(stderr, "RADISH_ASYNC_SYNC_SUBMIT waits=%u signals=%u\n",
              submit->wait_count, submit->signal_count);
   __sync_synchronize();
   const int64_t queue_start = device->trace ? os_time_get_nano() : 0;
   VkResult result = VK_SUCCESS;
   bool compute_tail = false;
   if (!async) {
      if (device->submit_in_fence_fd >= 0) {
         int wait_fd = device->submit_in_fence_fd;
         device->submit_in_fence_fd = -1;
         int64_t start = diag ? os_time_get_nano() : 0;
         int wait_result = sync_wait(wait_fd, -1);
         if (diag)
            device->diag.completion_wait_ns += os_time_get_nano() - start;
         close(wait_fd);
         if (wait_result < 0) {
            result = VK_ERROR_DEVICE_LOST;
            goto done;
         }
      }
      result = rd_window_drain(device, window, "cpu");
      if (result != VK_SUCCESS)
         goto done;
      bool measure_wait = diag && submit->wait_count;
      int64_t wait_start = measure_wait ? os_time_get_nano() : 0;
      result = vk_sync_wait_many(&device->vk, submit->wait_count,
         submit->waits, VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
      if (measure_wait)
         device->diag.completion_wait_ns += os_time_get_nano() - wait_start;
      if (result != VK_SUCCESS)
         goto done;
      /* The last batch can signal for all prior work on the same pipe. */
      compute_tail = deferred && !device->trace && softpin && submit->signal_count &&
         debug_get_option_compute_tail_fence() &&
         rd_find_compute_tail(device, submit, &last_work, &last_work_buffer);
      /* Use the tail export instead of requesting fds from every submission. */
      if (compute_tail)
         device->publish_signal_fence = false;
   }
   /* Command host work excludes only the explicit waits/readiness timed
    * inside this loop, not any waits before or after it. */
   const uint64_t accounted_before = diag ? rd_submit_diag_accounted_ns(&device->diag) : 0;
   const int64_t cmd_start = diag ? os_time_get_nano() : 0;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct rd_command_buffer *command = container_of(submit->command_buffers[i],
         struct rd_command_buffer, vk);
      util_dynarray_foreach(&command->commands, struct rd_command, recorded) {
         if (rd_trace_needs_resolve(device)) {
            result = rd_window_drain(device, window, "trace");
            if (result != VK_SUCCESS)
               goto commands_done;
            rd_trace_resolve(device, queue_start);
         }
         rd_trace_command_begin(device);
         int64_t start = profile ? os_time_get_nano() : 0;
         uint32_t seqno = device->seqno;
         uint64_t submit_count = device->submit_count;
         struct rd_submit_profile submit_profile = {0};
         struct rd_dispatch execution;
         const struct rd_dispatch *dispatch = &execution;
         const struct rd_command *executed = recorded;
         if (recorded->type == RD_CMD_DISPATCH) {
            result = rd_resolve_dispatch(&recorded->dispatch, &execution);
            if (result != VK_SUCCESS)
               goto commands_done;
         }
         bool native_indirect = recorded->type == RD_CMD_DISPATCH &&
            rd_native_indirect_supported(device, dispatch->pipeline, dispatch->indirect,
                                          dispatch->indirect_offset) &&
            list_is_empty(&device->active_queries);
         /* barriers need no CPU drain: every GPU chunk ends with a cache
          * flush and starts with UCHE invalidate + WFI, and same-pipe
          * submits execute in order; CPU-side ops below still drain */
         bool can_defer = !profile &&
            ((recorded->type == RD_CMD_RENDER && !recorded->render->has_timestamp) ||
             recorded->type == RD_CMD_BARRIER ||
             (recorded->type >= RD_CMD_COPY && recorded->type <= RD_CMD_UPDATE &&
              rd_transfer_gpu_supported(recorded->type, &recorded->transfer)) ||
             (recorded->type == RD_CMD_IMAGE_COPY &&
              rd_image_copy_gpu_supported(device, &recorded->image_transfer, small_copies)));
         if (recorded->type == RD_CMD_DISPATCH)
            can_defer = native_indirect || rd_compute_can_defer(async, deferred,
               recorded->dispatch.indirect,
               rd_window_pipeline(device, dispatch->pipeline, dispatch->indirect));
         if (!can_defer) {
            result = rd_window_drain(device, window,
               recorded->type == RD_CMD_BARRIER ? "barrier" : "cpu");
            if (result != VK_SUCCESS)
               goto commands_done;
         }
         if (recorded->type == RD_CMD_DISPATCH) {
            bool tail_fence = compute_tail && can_defer &&
               i == last_work_buffer && recorded == last_work;
            result = VK_SUCCESS;
            if (native_indirect) {
               result = rd_execute_native_indirect(device, dispatch, window);
            } else {
               if (dispatch->indirect)
                  result = rd_resolve_indirect(device, &execution);
               if (result == VK_SUCCESS)
                  result = rd_prepare_sampling(device, &execution);
               if (result == VK_SUCCESS)
                  result = rd_execute_dispatch(device, dispatch,
                                               profile ? &submit_profile : NULL,
                                               can_defer ? window : NULL, tail_fence);
               if (result == VK_SUCCESS)
                  rd_query_account_dispatch(device, dispatch);
            }
            if (dispatch->indirect && debug_get_option_native_indirect_debug()) {
               const struct ir3_shader_variant *v = dispatch->pipeline->variant;
               fprintf(stderr, "RADISH_INDIRECT path=%s result=%d instructions=%u loops=%u barrier=%u shared=%u params=%u\n",
                       native_indirect ? "native" : "cpu", result, v->instrlen,
                       v->loops, v->has_barrier, v->shared_size, v->need_driver_params);
            }
            if (execution.sampling_addresses)
               fd_bo_del(execution.sampling_addresses);
         } else if (small_copies && can_defer && recorded->type == RD_CMD_IMAGE_COPY) {
            unsigned count = rd_image_copy_batch_count(device, recorded,
                                                       util_dynarray_end(&command->commands));
            result = rd_execute_gpu_image_copy_batch(device, recorded, count, window);
            recorded += count - 1;
         } else if (recorded->type == RD_CMD_IMAGE_COPY || recorded->type == RD_CMD_IMAGE_CLEAR) {
            result = rd_execute_image_transfer(device, &recorded->image_transfer,
                                                recorded->type == RD_CMD_IMAGE_CLEAR,
                                                can_defer ? window : NULL);
         } else if (recorded->type >= RD_CMD_COPY && recorded->type <= RD_CMD_UPDATE) {
            unsigned count = deferred && !device->trace ?
               rd_transfer_batch_count(recorded, util_dynarray_end(&command->commands)) : 0;
            if (count > 1) {
               result = rd_execute_transfer_batch(device, recorded, count, window);
               recorded += count - 1;
            } else {
               result = rd_execute_transfer(device, recorded->type, &recorded->transfer,
                                            profile ? &submit_profile : NULL,
                                            can_defer ? window : NULL);
            }
         } else if (recorded->type == RD_CMD_BARRIER) {
            __sync_synchronize();
            result = VK_SUCCESS;
         } else if (recorded->type >= RD_CMD_EVENT_SET && recorded->type <= RD_CMD_EVENT_WAIT) {
            result = rd_execute_event(device, recorded->type, &recorded->event);
         } else if (recorded->type >= RD_CMD_QUERY_RESET && recorded->type <= RD_CMD_QUERY_COPY) {
            result = rd_execute_query(device, recorded->type, &recorded->query);
         } else if (recorded->type == RD_CMD_RENDER) {
            int64_t render_start = debug_get_option_submit_timing() ? os_time_get_nano() : 0;
            const struct rd_render *render = recorded->render;
            const struct rd_command *end = util_dynarray_end(&command->commands);
            const bool render_async = can_defer && async && i == last_work_buffer;
            unsigned subpass = 0;
            if (can_defer && !device->trace && render->gmem_subpass_role == RD_GMEM_SUBPASS_PRODUCER)
               subpass = rd_gmem_next_subpass(recorded, end);
            if (subpass) {
               const struct rd_command *next = &recorded[subpass];
               device->submit_out_fence = rd_render_tail_fence(next, last_work, render_async,
                                                              submit->signal_count);
               result = rd_try_gmem_fp16_subpasses(device, render, next->render, window);
               if (result == VK_NOT_READY)
                  subpass = 0;
            }
            unsigned batched = 0, batched_renders = 0;
            if (!subpass && debug_get_option_render_batch() && can_defer && !device->trace)
               batched = rd_render_batch_count(device, recorded, end, &batched_renders);
            if (subpass) {
               recorded += subpass;
            } else if (batched_renders > 1) {
               if (debug_get_option_render_batch_debug())
                  fprintf(stderr, "RADISH_RENDER_BATCH commands=%u renders=%u\n",
                          batched, batched_renders);
               bool batch_has_last_work = false;
               for (unsigned k = 0; k < batched; k++)
                  batch_has_last_work |= &recorded[k] == last_work;
               device->submit_out_fence = async && submit->signal_count &&
                  batch_has_last_work &&
                  rd_render_exports_fence(last_work->render) &&
                  debug_get_option_async_render_fence();
               result = rd_execute_render_batch(device, recorded, batched,
                                                can_defer ? window : NULL);
               recorded += batched - 1;
            } else {
               device->submit_out_fence = rd_render_tail_fence(recorded, last_work, render_async,
                                                              submit->signal_count);
               result = rd_execute_render(device, render, can_defer ? window : NULL);
            }
            device->submit_out_fence = false;
            if (debug_get_option_submit_timing())
               fprintf(stderr, "RADISH_RENDER_TIMING ns=%" PRId64 " depth_stencil=%u async=%u result=%d\n",
                       os_time_get_nano() - render_start,
                       render->depth.view != NULL || render->stencil.view != NULL,
                       async, result);
         } else if (recorded->type == RD_CMD_BLIT) {
            result = rd_execute_blit(device, &recorded->blit);
         } else {
            result = VK_ERROR_UNKNOWN;
         }
         if (device->trace) {
            struct rd_trace_record info = {
               .type = executed->type,
            };
            if (executed->type == RD_CMD_DISPATCH) {
               const struct ir3_shader_variant *v = dispatch->pipeline->variant;
               info.seq = device->trace->dispatch_seq++;
               info.pipeline = dispatch->pipeline;
               memcpy(info.grid, dispatch->grid, sizeof(info.grid));
               for (unsigned i = 0; i < 3; i++)
                  info.local[i] = v->local_size[i];
               info.instrlen = v->instrlen;
               info.max_reg = v->info.max_reg + 1;
               info.max_half_reg = v->info.max_half_reg + 1;
               info.barrier = v->has_barrier;
               info.shared_size = v->shared_size;
            } else if (recorded->type >= RD_CMD_COPY && recorded->type <= RD_CMD_UPDATE) {
               info.bytes = executed->transfer.size;
            }
            rd_trace_command_end(device, &info);
         }
         if (profile) {
            int64_t elapsed = os_time_get_nano() - start;
            uint32_t chunks = device->seqno - seqno;
            uint64_t submits = device->submit_count - submit_count;
            if (executed->type == RD_CMD_DISPATCH) {
               const struct rd_dispatch *d = dispatch;
               const struct ir3_shader_variant *v = d->pipeline->variant;
               fprintf(stderr, "RADISH_PROFILE dispatch pipeline=%p grid=%u,%u,%u local=%u,%u,%u barrier=%u loops=%u instrlen=%u chunks=%" PRIu64 " submits=%" PRIu64 " ns=%" PRId64 " submit_ns=%" PRId64 " submit_max_ns=%" PRId64 " result=%d\n",
                       (void *)d->pipeline, d->grid[0], d->grid[1], d->grid[2],
                       v->local_size[0], v->local_size[1], v->local_size[2],
                       (unsigned)v->has_barrier, v->loops, v->instrlen,
                       submit_profile.chunks, submits, elapsed, submit_profile.total_ns,
                       submit_profile.max_ns, result);
            } else if (executed->type == RD_CMD_IMAGE_COPY || executed->type == RD_CMD_IMAGE_CLEAR) {
               const struct rd_image_transfer *t = &executed->image_transfer;
               fprintf(stderr, "RADISH_PROFILE image_transfer type=%u bytes=%" PRIu64 " ns=%" PRId64 " result=%d\n",
                       (unsigned)executed->type, (uint64_t)t->row_bytes * t->rows * t->slices,
                       elapsed, result);
            } else if (executed->type >= RD_CMD_COPY && executed->type <= RD_CMD_UPDATE) {
               fprintf(stderr, "RADISH_PROFILE transfer type=%u bytes=%" PRIu64 " chunks=%u submits=%" PRIu64 " ns=%" PRId64 " submit_ns=%" PRId64 " submit_max_ns=%" PRId64 " result=%d\n",
                       (unsigned)executed->type, (uint64_t)executed->transfer.size,
                       chunks, submits, elapsed, submit_profile.total_ns,
                       submit_profile.max_ns, result);
            } else {
               fprintf(stderr, "RADISH_PROFILE synchronization type=%u submits=%" PRIu64 " ns=%" PRId64 " result=%d\n",
                       (unsigned)executed->type, submits, elapsed, result);
            }
         }
         if (result != VK_SUCCESS) {
            rd_window_drain(device, window, "error");
            goto commands_done;
         }
      }
   }
commands_done:
   if (diag)
      rd_submit_diag_end_commands(&device->diag, os_time_get_nano() - cmd_start,
                                  accounted_before);
   if (result != VK_SUCCESS)
      goto done;
   rd_trace_resolve(device, queue_start);
   if (async) {
      if (device->submit_in_fence_fd < 0 && submit->signal_count && window->count &&
          window->pending[window->count - 1].fence->use_fence_fd) {
         result = rd_signal_submit_fence(device, window,
                                        submit->signal_count, submit->signals);
      } else if (device->submit_in_fence_fd >= 0 ||
          (submit->signal_count && window->count)) {
         result = rd_submit_sync_marker(device, window,
                                        submit->signal_count, submit->signals);
         if (diag)
            device->diag.markers++;
      } else if (submit->signal_count) {
         result = vk_sync_signal_many(&device->vk, submit->signal_count,
                                       submit->signals);
         if (diag && result == VK_SUCCESS)
            device->diag.cpu_signalled = true;
      }
   } else if ((device->publish_signal_fence || compute_tail) && window->count) {
      result = rd_signal_submit_fence(device, window,
                                     submit->signal_count, submit->signals);
   } else {
      result = rd_window_drain(device, window, "final");
      if (result == VK_SUCCESS) {
         result = vk_sync_signal_many(&device->vk, submit->signal_count,
                                       submit->signals);
         if (diag && result == VK_SUCCESS && submit->signal_count)
            device->diag.cpu_signalled = true;
      }
   }
   device->publish_signal_fence = false;
done:
   if (diag)
      rd_submit_diag_report(device, submit, async, result);
   return result == VK_SUCCESS ? VK_SUCCESS : rd_queue_fail(queue);
}
