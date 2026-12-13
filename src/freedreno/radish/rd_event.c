#include "rd_private.h"
#include "rd_dependency.h"
#include <time.h>

VKAPI_ATTR VkResult VKAPI_CALL
rd_CreateEvent(VkDevice handle, const VkEventCreateInfo *info,
               const VkAllocationCallbacks *allocator, VkEvent *out)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   *out = VK_NULL_HANDLE;
   if (info->flags & ~VK_EVENT_CREATE_DEVICE_ONLY_BIT)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   struct rd_event *event = vk_object_zalloc(&device->vk, allocator,
      sizeof(*event), VK_OBJECT_TYPE_EVENT);
   if (!event)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   if (mtx_init(&event->mutex, mtx_plain) != thrd_success) {
      vk_object_free(&device->vk, allocator, event);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   if (cnd_init(&event->condition) != thrd_success) {
      mtx_destroy(&event->mutex);
      vk_object_free(&device->vk, allocator, event);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   *out = rd_event_to_handle(event);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
rd_DestroyEvent(VkDevice handle, VkEvent event_handle,
                const VkAllocationCallbacks *allocator)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_event, event, event_handle);
   if (!event)
      return;
   cnd_destroy(&event->condition);
   mtx_destroy(&event->mutex);
   vk_object_free(&device->vk, allocator, event);
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_GetEventStatus(VkDevice handle, VkEvent event_handle)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_event, event, event_handle);
   VkResult result = vk_device_check_status(&device->vk);
   if (result != VK_SUCCESS)
      return result;
   mtx_lock(&event->mutex);
   result = event->signaled ? VK_EVENT_SET : VK_EVENT_RESET;
   mtx_unlock(&event->mutex);
   return result;
}

static VkResult
rd_event_set_state(struct rd_device *device, struct rd_event *event, bool set)
{
   VkResult result = vk_device_check_status(&device->vk);
   if (result != VK_SUCCESS)
      return result;
   mtx_lock(&event->mutex);
   event->signaled = set;
   if (set)
      cnd_broadcast(&event->condition);
   mtx_unlock(&event->mutex);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_SetEvent(VkDevice handle, VkEvent event_handle)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_event, event, event_handle);
   return rd_event_set_state(device, event, true);
}

VKAPI_ATTR VkResult VKAPI_CALL
rd_ResetEvent(VkDevice handle, VkEvent event_handle)
{
   VK_FROM_HANDLE(rd_device, device, handle);
   VK_FROM_HANDLE(rd_event, event, event_handle);
   return rd_event_set_state(device, event, false);
}

static void
rd_record_event(struct rd_command_buffer *command, enum rd_command_type type,
                 VkEvent event_handle)
{
   VK_FROM_HANDLE(rd_event, event, event_handle);
   if (!event) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   struct rd_command *recorded = rd_command_append(command, type);
   if (recorded)
      recorded->event.event = event;
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdSetEvent2(VkCommandBuffer handle, VkEvent event,
                const VkDependencyInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   rd_CmdPipelineBarrier2(handle, info);
   rd_record_event(command, RD_CMD_EVENT_SET, event);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdResetEvent2(VkCommandBuffer handle, VkEvent event,
                  VkPipelineStageFlags2 stage)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   rd_record_event(command, RD_CMD_EVENT_RESET, event);
}

VKAPI_ATTR void VKAPI_CALL
rd_CmdWaitEvents2(VkCommandBuffer handle, uint32_t count,
                  const VkEvent *events, const VkDependencyInfo *infos)
{
   VK_FROM_HANDLE(rd_command_buffer, command, handle);
   if (count && (!events || !infos)) {
      rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
      return;
   }
   for (uint32_t i = 0; i < count; i++) {
      if (!events[i] || !rd_dependency_info_valid(&infos[i])) {
         rd_set_error(&command->vk, VK_ERROR_UNKNOWN);
         return;
      }
   }
   /* An inherited render has no local start at which to insert the waits. */
   if (command->render_continue) {
      rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
      return;
   }
   uint32_t render_index = UINT32_MAX;
   if (command->render) {
      uint32_t index = 0;
      util_dynarray_foreach(&command->commands, struct rd_command, recorded) {
         if (recorded->type == RD_CMD_RENDER && recorded->render == command->render) {
            /* Use the first execution of this batch, never a later alias. */
            render_index = index;
            break;
         }
         index++;
      }
      if (render_index == UINT32_MAX) {
         rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
         return;
      }
      /* Hoisting is safe when the last local state change was a SET before
       * this render. With no local state change, the matching SET may legally
       * come from an earlier command buffer in submission order, so trust the
       * application there. Never move a wait ahead of a local state change. */
      for (uint32_t i = 0; i < count; i++) {
         VK_FROM_HANDLE(rd_event, event, events[i]);
         bool any_local_change = false, set_before_render = false;
         index = 0;
         util_dynarray_foreach(&command->commands, struct rd_command, recorded) {
            if ((recorded->type == RD_CMD_EVENT_SET || recorded->type == RD_CMD_EVENT_RESET) &&
                recorded->event.event == event) {
               any_local_change = true;
               set_before_render = recorded->type == RD_CMD_EVENT_SET && index < render_index;
            }
            index++;
         }
         if (!event || (any_local_change && !set_before_render)) {
            rd_set_error(&command->vk, VK_ERROR_FEATURE_NOT_PRESENT);
            return;
         }
      }
   }
   uint32_t before = util_dynarray_num_elements(&command->commands, struct rd_command);
   for (uint32_t i = 0; i < count; i++)
      rd_record_event(command, RD_CMD_EVENT_WAIT, events[i]);
   for (uint32_t i = 0; i < count; i++) {
      if (!rd_dependency_has_effect(&infos[i]))
         continue;
      bool trailing = command->render && command->render->trailing_barrier;
      rd_CmdPipelineBarrier2(handle, &infos[i]);
      if (command->render) {
         /* Keep the trailing draw barrier above, but also execute the wait's
          * memory dependency before the render. RD_CMD_BARRIER performs full
          * synchronization, like an out-of-render PipelineBarrier2. */
         struct rd_command *barrier = rd_command_append(command, RD_CMD_BARRIER);
         if (barrier)
            barrier->render_pass_barrier = command->vk.runtime_rp_barrier;
         /* With no preceding draw, the hoisted dependency plus render-start
          * invalidate is sufficient. Never clear an earlier barrier, or a
          * dependency between already-recorded and future draws. */
         if (!command->render->draws.size)
            command->render->trailing_barrier = trailing;
      }
   }
   if (render_index != UINT32_MAX && command->vk.record_result == VK_SUCCESS) {
      /* Renders are aggregated at recording time. Put the CPU waits before
       * the whole batch, not after it. Queue execution drains before events;
       * the render then starts with the usual cache invalidate and WFI. */
      struct rd_command *recorded = command->commands.data;
      uint32_t total = util_dynarray_num_elements(&command->commands, struct rd_command);
      uint32_t hoisted = total - before;
      for (uint32_t i = 0; i < hoisted; i++) {
         struct rd_command wait = recorded[before + i];
         memmove(&recorded[render_index + i + 1], &recorded[render_index + i],
                 (before - render_index) * sizeof(*recorded));
         recorded[render_index + i] = wait;
      }
   }
}

VkResult
rd_execute_event(struct rd_device *device, enum rd_command_type type,
                  const struct rd_event_command *command)
{
   struct rd_event *event = command->event;
   if (type != RD_CMD_EVENT_WAIT)
      return rd_event_set_state(device, event, type == RD_CMD_EVENT_SET);
   VkResult result = VK_SUCCESS;
   /* Host events have no Vulkan timeout: vkSetEvent may legally arrive at
    * any later time. Short timed waits only poll for device loss; never
    * apply the GPU watchdog budget to valid host synchronization. */
   mtx_lock(&event->mutex);
   while (!event->signaled) {
      if (vk_device_is_lost(&device->vk)) {
         result = VK_ERROR_DEVICE_LOST;
         break;
      }
      struct timespec deadline;
      if (!timespec_get(&deadline, TIME_UTC)) {
         result = VK_ERROR_UNKNOWN;
         break;
      }
      deadline.tv_nsec += 10000000;
      if (deadline.tv_nsec >= 1000000000) {
         deadline.tv_sec++;
         deadline.tv_nsec -= 1000000000;
      }
      int wait = cnd_timedwait(&event->condition, &event->mutex, &deadline);
      if (wait != thrd_success && wait != thrd_timedout) {
         result = VK_ERROR_UNKNOWN;
         break;
      }
   }
   mtx_unlock(&event->mutex);
   return result;
}
