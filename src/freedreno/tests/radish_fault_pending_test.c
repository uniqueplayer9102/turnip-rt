/* SPDX-License-Identifier: MIT */
/* Regression: a signaled out-fence must not mask a GPU fault. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
enum vk_sync_flags { VK_SYNC_IS_TIMELINE = 1 };
struct vk_sync { enum vk_sync_flags flags; const struct vk_sync_type *type; VkResult import_result; };
struct vk_sync_type { int import_sync_file, export_sync_file; };
struct vk_sync_signal { struct vk_sync *sync; uint64_t signal_value; };
struct vk_device { void *sync; };
struct fd_fence { bool use_fence_fd; int fence_fd; };
struct rd_pending_submit { struct fd_fence *fence; };
struct rd_submit_window { struct rd_pending_submit pending[4]; unsigned count; };
struct rd_submit_diag { uint64_t id, fence_imported, cpu_signalled; };
struct rd_device { struct vk_device vk; struct fd_pipe *pipe; uint64_t faults; struct rd_submit_diag diag; };
struct fd_pipe { int unused; };
enum fd_param_id { FD_CTX_FAULTS };
static uint64_t live_faults;

static int fd_pipe_get_param(struct fd_pipe *pipe, enum fd_param_id id, uint64_t *value)
{
   assert(pipe && id == FD_CTX_FAULTS);
   *value = live_faults;
   return 0;
}

static VkResult
vk_sync_import_sync_file(struct vk_device *dev, struct vk_sync *sync, int fd)
{
   assert(dev && fd >= 0);
   return sync->import_result;
}

static VkResult
rd_import_sync_file_at_value(struct rd_device *dev, struct vk_sync *sync,
                             uint64_t value, int fd)
{
   assert(!dev->pipe->unused);
   assert(!(sync->flags & VK_SYNC_IS_TIMELINE) && value == 0);
   return vk_sync_import_sync_file(&dev->vk, sync, fd);
}

static VkResult rd_window_drain(struct rd_device *device,
                                  struct rd_submit_window *window, const char *reason)
{
   (void)device; (void)window; (void)reason;
   return VK_SUCCESS;
}

static VkResult vk_sync_signal_many(struct vk_device *dev, uint32_t count,
                                    const struct vk_sync_signal *signals)
{
   assert(dev && count && signals);
   return VK_SUCCESS;
}

#include "fault_pending_under_test.h"

static struct rd_device device;
static struct fd_pipe pipe;
static struct fd_fence fence;
static struct rd_submit_window window;
static struct vk_sync sync;
static struct vk_sync_signal signals[1];

static void reset(bool fd_ok)
{
   fence = (struct fd_fence) { .use_fence_fd = fd_ok, .fence_fd = fd_ok ? 3 : -1 };
   window = (struct rd_submit_window) { .count = 1 };
   window.pending[0].fence = &fence;
   sync = (struct vk_sync) { .flags = 0 };
   signals[0] = (struct vk_sync_signal) { .sync = &sync, .signal_value = 0 };
   device = (struct rd_device) { .pipe = &pipe, .faults = 7 };
   live_faults = 7;
}

int main(void)
{
   /* Faulted job, signaled out-fence, no later reap: must lose. */
   reset(true);
   live_faults = 8;
   assert(rd_signal_submit_fence(&device, &window, 1, signals) ==
          VK_ERROR_DEVICE_LOST);
   assert(!device.diag.fence_imported);

   /* Clean run still publishes through the exported fence. */
   reset(true);
   assert(rd_signal_submit_fence(&device, &window, 1, signals) == VK_SUCCESS);
   assert(device.diag.fence_imported || !device.diag.id);
   return 0;
}
