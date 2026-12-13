#include "rd_private.h"
#include "vk_common_entrypoints.h"
#include "rd_trace.h"
#include "drm-uapi/drm.h"
#include "util/os_time.h"
#include "util/stack_array.h"
#include "util/u_sync_provider.h"
#include <errno.h>
#include <time.h>
#include <pwd.h>

DEBUG_GET_ONCE_BOOL_OPTION(pending_kernel_wait, "RADISH_PENDING_KERNEL_WAIT", true)
DEBUG_GET_ONCE_BOOL_OPTION(pending_blocking_wait, "RADISH_PENDING_BLOCKING_WAIT", false)

static VkResult
rd_device_get_timestamp(struct vk_device *vk_device, uint64_t *timestamp)
{
   struct rd_device *device = container_of(vk_device, struct rd_device, vk);
   return fd_pipe_get_param(device->pipe, FD_TIMESTAMP, timestamp) == 0 ?
      VK_SUCCESS : VK_ERROR_UNKNOWN;
}

static VkResult
rd_device_check_status(struct vk_device *vk_device)
{
   struct rd_device *device = container_of(vk_device, struct rd_device, vk);
   uint64_t faults = 0;
   if (fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &faults) ||
       faults != device->faults)
      return vk_device_set_lost(vk_device, "Radish GPU fault detected");
   return VK_SUCCESS;
}

void
rd_wake_device_waiters(struct vk_device *device)
{
   list_for_each_entry(struct vk_queue, queue, &device->queues, link) {
      mtx_lock(&queue->submit.mutex);
      cnd_broadcast(&queue->submit.pop);
      cnd_broadcast(&queue->submit.push);
      mtx_unlock(&queue->submit.mutex);
   }
}

static VkResult
rd_sync_wait_binary_available(struct util_sync_provider *sync, uint32_t count,
                              const struct vk_sync_wait *waits,
                              enum vk_sync_wait_flags flags, uint64_t deadline)
{
   if (!sync || !sync->timeline_wait)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   STACK_ARRAY(uint32_t, handles, count);
   STACK_ARRAY(uint64_t, points, count);
   VkResult result = VK_ERROR_OUT_OF_HOST_MEMORY;
   if (!handles || !points)
      goto done;

   for (uint32_t i = 0; i < count; i++) {
      const struct vk_drm_syncobj *obj = vk_sync_as_drm_syncobj(waits[i].sync);
      if (!obj) {
         result = VK_ERROR_FEATURE_NOT_PRESENT;
         goto done;
      }
      handles[i] = obj->syncobj;
      points[i] = 0;
   }

   /* Point zero is the binary payload even for the timeline ioctl. Wait
    * for a fence to be installed, not for the GPU to signal that fence. */
   unsigned wait_flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE |
                         DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
   if (!(flags & VK_SYNC_WAIT_ANY))
      wait_flags |= DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
   int ret = sync->timeline_wait(sync, handles, points, count,
                                 MIN2(deadline, (uint64_t)INT64_MAX), wait_flags, NULL);
   switch (ret) {
   case 0:
      result = VK_SUCCESS;
      break;
   case -ETIME:
      result = VK_TIMEOUT;
      break;
   case -EINVAL:
   case -ENOTTY:
   case -EOPNOTSUPP:
   case -ENOSYS:
      result = VK_ERROR_FEATURE_NOT_PRESENT;
      break;
   case -ENOMEM:
      break;
   default:
      result = VK_ERROR_UNKNOWN;
      break;
   }

done:
   STACK_ARRAY_FINISH(points);
   STACK_ARRAY_FINISH(handles);
   return result;
}

VkResult
rd_sync_wait_many(struct vk_device *device, uint32_t count,
                   const struct vk_sync_wait *waits,
                   enum vk_sync_wait_flags flags, uint64_t deadline)
{
   struct rd_physical_device *physical =
      container_of(device->physical, struct rd_physical_device, vk);
   if (!physical->sync_wait_many)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   bool binary_pending = count && (flags & VK_SYNC_WAIT_PENDING) &&
       !vk_sync_waits_have_timeline(count, waits);
   bool kernel_pending = binary_pending && debug_get_option_pending_kernel_wait();
   bool poll_pending = binary_pending && !debug_get_option_pending_blocking_wait();
   for (;;) {
      if (vk_device_is_lost_no_report(device)) {
         rd_wake_device_waiters(device);
         return VK_ERROR_DEVICE_LOST;
      }
      uint64_t now = os_time_get_nano();
      uint64_t slice = now > UINT64_MAX - 100000000ull ? UINT64_MAX :
                       now + 100000000ull;
      if (slice > deadline)
         slice = deadline;
      VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
      if (kernel_pending) {
         result = rd_sync_wait_binary_available(device->sync, count, waits, flags, slice);
         if (result == VK_ERROR_FEATURE_NOT_PRESENT)
            kernel_pending = false;
      }
      bool poll = !kernel_pending && poll_pending;
      if (!kernel_pending)
         result = physical->sync_wait_many(device, count, waits, flags, poll ? 0 : slice);
      if (vk_device_is_lost_no_report(device)) {
         rd_wake_device_waiters(device);
         return VK_ERROR_DEVICE_LOST;
      }
      if (result == VK_ERROR_DEVICE_LOST) {
         vk_device_set_lost(device, "Radish sync wait failed");
         rd_wake_device_waiters(device);
         return VK_ERROR_DEVICE_LOST;
      }
      if (result != VK_TIMEOUT || (!poll && slice == deadline))
         return result;
      if (poll) {
         now = os_time_get_nano();
         if (now >= deadline)
            return VK_TIMEOUT;
         uint64_t delay = deadline - now;
         if (delay > 1000000ull)
            delay = 1000000ull;
         struct timespec sleep_time = { .tv_sec = 0, .tv_nsec = delay };
         nanosleep(&sleep_time, NULL);
      }
   }
}

/* Lazily allocate device-wide VSC buffers on the serialized submit path.
 * Failure leaves all handles NULL so the normal GMEM path remains usable. */
bool
rd_init_vsc(struct rd_device *device)
{
   if (device->vsc_size_bo)
      return true;
   for (uint32_t i = 0; i < ARRAY_SIZE(device->vsc_pipe_bo); i++) {
      device->vsc_pipe_bo[i] = fd_bo_new(device->fd, 0x20000, 0, "vsc_pipe[%u]", i);
      if (!device->vsc_pipe_bo[i])
         goto fail;
   }
   device->vsc_size_bo = fd_bo_new(device->fd, 64, 0, "vsc_size");
   if (device->vsc_size_bo)
      return true;
 fail:
   for (uint32_t i = 0; i < ARRAY_SIZE(device->vsc_pipe_bo); i++) {
      if (device->vsc_pipe_bo[i])
         fd_bo_del(device->vsc_pipe_bo[i]);
      device->vsc_pipe_bo[i] = NULL;
   }
   if (device->vsc_size_bo)
      fd_bo_del(device->vsc_size_bo);
   device->vsc_size_bo = NULL;
   return false;
}

static void
rd_fini_vsc(struct rd_device *device)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(device->vsc_pipe_bo); i++) {
      if (device->vsc_pipe_bo[i])
         fd_bo_del(device->vsc_pipe_bo[i]);
   }
   if (device->vsc_size_bo)
      fd_bo_del(device->vsc_size_bo);
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateDevice(VkPhysicalDevice handle, const VkDeviceCreateInfo *info,
                const VkAllocationCallbacks *allocator, VkDevice *out)
{
   VK_FROM_HANDLE(rd_physical_device, physical, handle);
   *out = VK_NULL_HANDLE;
   const VkDeviceGroupDeviceCreateInfo *group =
      vk_find_struct_const(info->pNext, DEVICE_GROUP_DEVICE_CREATE_INFO);
   if (group && group->physicalDeviceCount &&
       (group->physicalDeviceCount != 1 || group->pPhysicalDevices[0] != handle))
      return VK_ERROR_INITIALIZATION_FAILED;
   if (info->queueCreateInfoCount != 1 ||
       info->pQueueCreateInfos[0].queueFamilyIndex != 0 ||
       info->pQueueCreateInfos[0].queueCount != 1 ||
       info->pQueueCreateInfos[0].flags)
      return VK_ERROR_INITIALIZATION_FAILED;
   struct rd_device *device = vk_zalloc2(&physical->vk.instance->alloc, allocator,
      sizeof(*device), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!device)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   device->submit_in_fence_fd = -1;
   struct vk_device_dispatch_table dispatch;
   vk_device_dispatch_table_from_entrypoints(&dispatch, &rd_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dispatch, &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&dispatch, &vk_common_device_entrypoints, false);
   VkResult result = vk_device_init(&device->vk, &physical->vk, &dispatch,
                                    info, allocator);
   if (result != VK_SUCCESS) {
      vk_free2(&physical->vk.instance->alloc, allocator, device);
      return result;
   }
   device->vk.get_timestamp = rd_device_get_timestamp;
   device->vk.check_status = rd_device_check_status;
   bool queue_initialized = false, meta_initialized = false;
   const char *marker = debug_get_option("RADISH_GMEM_DISABLE_FILE", NULL);
   if (marker) {
      if (*marker)
         device->gmem_disable_file = vk_strdup(&device->vk.alloc, marker,
                                               VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   } else {
      struct passwd entry, *user = NULL;
      char buffer[4096];
      if (!getpwuid_r(geteuid(), &entry, buffer, sizeof(buffer), &user) && user && user->pw_dir) {
         device->gmem_disable_file = vk_asprintf(&device->vk.alloc,
            VK_SYSTEM_ALLOCATION_SCOPE_DEVICE, "%s/.local/radish/gmem_disabled", user->pw_dir);
         if (!device->gmem_disable_file) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto fail;
         }
      }
   }
   if (marker && *marker && !device->gmem_disable_file) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail;
   }
   device->queue_priority =
      info->pQueueCreateInfos[0].pQueuePriorities[0] >= 0.5f;
   device->fd = fd_device_ref(physical->fd);
   uint32_t priority = fd_device_version(device->fd) >= FD_VERSION_SUBMIT_QUEUES ?
      1 - device->queue_priority : 1;
   device->pipe = fd_pipe_new2(device->fd, FD_PIPE_3D, priority);
   if (!device->pipe) {
      result = VK_ERROR_INITIALIZATION_FAILED;
      goto fail;
   }
   if (fd_pipe_get_param(device->pipe, FD_CTX_FAULTS, &device->faults)) {
      result = VK_ERROR_INITIALIZATION_FAILED;
      goto fail;
   }
   vk_device_set_drm_fd(&device->vk, physical->render_fd);
   if (device->vk.sync && physical->sync_type.import_sync_file &&
       physical->sync_type.export_sync_file)
      device->vk.copy_sync_payloads = vk_drm_syncobj_copy_payloads;
   vk_device_enable_threaded_submit(&device->vk);
   list_inithead(&device->active_queries);
   result = vk_queue_init(&device->queue, &device->vk,
                          &info->pQueueCreateInfos[0], 0);
   if (result != VK_SUCCESS)
      goto fail;
   queue_initialized = true;
   simple_mtx_init(&device->query_mutex, mtx_plain);
   device->query_mutex_initialized = true;
   device->queue.driver_submit = rd_queue_submit;
   device->vk.command_buffer_ops = &rd_command_buffer_ops;
   device->info = fd_dev_info(fd_pipe_dev_id(device->pipe));
   uint64_t gmem_size = 0;
   if (!fd_pipe_get_param(device->pipe, FD_GMEM_SIZE, &gmem_size) &&
       gmem_size && gmem_size <= UINT32_MAX) {
      device->gmem_size = (uint32_t)gmem_size;
      device->gmem_size_valid = true;
      uint64_t gmem_base = 0;
      if (!fd_pipe_get_param(device->pipe, FD_GMEM_BASE, &gmem_base))
         device->gmem_base = gmem_base;
   }
   if (device->gmem_size_valid && debug_get_bool_option("RADISH_DEBUG_ERRORS", false))
      fprintf(stderr, "radish: gmem size=0x%x base=0x%" PRIx64 "\n",
              device->gmem_size, device->gmem_base);
   const struct ir3_compiler_options options = {
      .disable_cache = !debug_get_bool_option("RADISH_SHADER_DISK_CACHE", false),
   };
   device->compiler = ir3_compiler_create(device->fd, fd_pipe_dev_id(device->pipe),
                                         &device->info, &options);
   device->control = fd_bo_new(device->fd, 4096, 0, "radish-control");
   if (!device->compiler || !device->control) {
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      goto fail;
   }
   device->compiler->nir_options.lower_device_index_to_zero = true;
   simple_mtx_init(&device->meta_mutex, mtx_plain);
   meta_initialized = true;
   rd_trace_init(device);
   result = rd_init_border_colors(device);
   if (result == VK_SUCCESS)
      result = vk_queue_enable_submit_thread(&device->queue);
   if (result != VK_SUCCESS)
      goto fail;
   *out = rd_device_to_handle(device);
   return VK_SUCCESS;
fail:
   if (queue_initialized)
      vk_queue_finish(&device->queue);
   if (device->query_mutex_initialized)
      simple_mtx_destroy(&device->query_mutex);
   if (meta_initialized) {
      rd_trace_finish(device);
      simple_mtx_destroy(&device->meta_mutex);
   }
   if (device->border_colors)
      fd_bo_del(device->border_colors);
   rd_fini_vsc(device);
   if (device->control)
      fd_bo_del(device->control);
   if (device->compiler)
      ir3_compiler_destroy(device->compiler);
   if (device->pipe)
      fd_pipe_del(device->pipe);
   if (device->fd)
      fd_device_del(device->fd);
   vk_free(&device->vk.alloc, device->gmem_disable_file);
   vk_device_finish(&device->vk);
   vk_free(&device->vk.alloc, device);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
rd_DestroyDevice(VkDevice handle, const VkAllocationCallbacks *allocator)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   if (!device)
      return;
   vk_queue_finish(&device->queue);
   rd_queue_drain_pending(device);
   rd_meta_finish(device);
   simple_mtx_destroy(&device->meta_mutex);
   simple_mtx_destroy(&device->query_mutex);
   rd_trace_finish(device);
   rd_fini_vsc(device);
   fd_bo_del(device->border_colors);
   fd_bo_del(device->control);
   ir3_compiler_destroy(device->compiler);
   fd_pipe_del(device->pipe);
   fd_device_del(device->fd);
   vk_free(&device->vk.alloc, device->gmem_disable_file);
   vk_device_finish(&device->vk);
   vk_free(&device->vk.alloc, device);
}
