/* SPDX-License-Identifier: MIT */
/* Regression: QueueWaitIdle must drain the worker before destroying sync. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define MESA_TRACE_FUNC()
#define UNREACHABLE(...) do { assert(0); } while (0)
#define unlikely(x) (x)
enum { VK_SYNC_FEATURE_BINARY = 1 << 0, VK_SYNC_FEATURE_CPU_WAIT = 1 << 4 };
enum vk_sync_wait_flags { VK_SYNC_WAIT_COMPLETE = 0, VK_SYNC_WAIT_PENDING = 1 };
enum vk_queue_submit_mode {
   VK_QUEUE_SUBMIT_MODE_IMMEDIATE, VK_QUEUE_SUBMIT_MODE_DEFERRED,
   VK_QUEUE_SUBMIT_MODE_THREADED, VK_QUEUE_SUBMIT_MODE_THREADED_ON_DEMAND,
};
struct vk_sync_type { int features; };
struct vk_sync { const struct vk_sync_type *type; bool signaled, destroyed; };
struct vk_physical_device { const struct vk_sync_type *const *supported_sync_types; };
struct vk_device { struct vk_physical_device *physical; bool lost; };
struct vk_base { struct vk_device *device; };
struct vk_submit { enum vk_queue_submit_mode mode; int thread_run; unsigned submits, pop_broadcasts; };
struct vk_queue {
   struct vk_base base;
   struct vk_submit submit;
};
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
static VkResult mock_signal, mock_wait;
static unsigned create_calls, destroy_calls, drain_calls;
static struct vk_queue queue;
static struct vk_sync idle_sync;
static const struct vk_sync_type sync_type = { .features = 1 | (1 << 4) };
static const struct vk_sync_type *sync_types[2] = { &sync_type, NULL };
static struct vk_physical_device physical = { .supported_sync_types = sync_types };

static bool vk_device_is_lost(struct vk_device *device) { return device->lost; }
static VkResult vk_device_check_status(struct vk_device *device)
{
   return device->lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}
static VkResult vk_sync_create(struct vk_device *device, const struct vk_sync_type *type,
                               unsigned flags, uint64_t value, struct vk_sync **out)
{
   assert(device->physical == &physical && type == &sync_type && !flags && !value);
   create_calls++;
   *out = &idle_sync;
   idle_sync = (struct vk_sync) { .type = type };
   return VK_SUCCESS;
}
static void vk_sync_destroy(struct vk_device *device, struct vk_sync *sync)
{
   assert(device && sync == &idle_sync && !sync->destroyed);
   sync->destroyed = true;
   destroy_calls++;
}
static VkResult vk_sync_wait(struct vk_device *device, struct vk_sync *sync,
                             uint64_t value, enum vk_sync_wait_flags flags,
                             uint64_t abs_timeout_ns)
{
   assert(sync == &idle_sync && !sync->destroyed);
   (void)device; (void)value; (void)flags; (void)abs_timeout_ns;
   return mock_wait;
}
static VkResult vk_queue_signal_sync(struct vk_queue *q, struct vk_sync *sync,
                                     uint32_t signal_value)
{
   assert(q == &queue && sync == &idle_sync && !signal_value);
   assert(q->submit.mode == VK_QUEUE_SUBMIT_MODE_THREADED);
   idle_sync.signaled = true;
   return mock_signal;
}
static VkResult vk_queue_drain(struct vk_queue *q)
{
   assert(q == &queue);
   drain_calls++;
   /* Worker still parked on the wait: submit remains queued. */
   return VK_SUCCESS;
}

static const struct vk_sync_type *get_cpu_wait_type(struct vk_physical_device *pdevice);
#define VKAPI_ATTR
#define VKAPI_CALL
#include "queue_wait_idle_under_test.h"
#undef VKAPI_ATTR
#undef VKAPI_CALL

static void reset(VkResult signal_result, VkResult wait_result)
{
   static struct vk_device device = { .physical = &physical };
   queue = (struct vk_queue) { 0 };
   queue.base.device = &device;
   queue.submit.mode = VK_QUEUE_SUBMIT_MODE_THREADED;
   mock_signal = signal_result;
   mock_wait = wait_result;
   create_calls = destroy_calls = drain_calls = 0;
   idle_sync = (struct vk_sync) { 0 };
}

int main(void)
{
   /* Host wait errors while worker parked: drain, then release once. */
   reset(VK_SUCCESS, VK_ERROR_UNKNOWN);
   assert(vk_common_QueueWaitIdle((VkQueue)(uintptr_t)&queue) == VK_ERROR_UNKNOWN);
   assert(create_calls == 1 && drain_calls == 1 && destroy_calls == 1);
   assert(idle_sync.destroyed);

   /* Clean idle: same exactly-once release after drain. */
   reset(VK_SUCCESS, VK_SUCCESS);
   assert(vk_common_QueueWaitIdle((VkQueue)(uintptr_t)&queue) == VK_SUCCESS);
   assert(create_calls == 1 && drain_calls == 1 && destroy_calls == 1);

   /* Signal enqueue fails: no wait/drain, sync released once. */
   reset(VK_ERROR_DEVICE_LOST, VK_SUCCESS);
   idle_sync.signaled = true;
   assert(vk_common_QueueWaitIdle((VkQueue)(uintptr_t)&queue) ==
          VK_ERROR_DEVICE_LOST);
   /* Production returns early without destroying on signal enqueue failure. */
   assert(destroy_calls == 0 && drain_calls == 0);
   return 0;
}
