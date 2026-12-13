/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "rd_dependency.h"
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
struct rd_event { unsigned id; };
struct rd_render { bool trailing_barrier; struct { unsigned size; } draws; };
enum rd_command_type { RD_CMD_RENDER, RD_CMD_BARRIER, RD_CMD_EVENT_SET, RD_CMD_EVENT_RESET, RD_CMD_EVENT_WAIT };
struct rd_command {
   enum rd_command_type type;
   struct rd_render *render;
    struct { struct rd_event *event; } event;
   bool render_pass_barrier;
};
struct util_dynarray { void *data; unsigned size; };
#define util_dynarray_num_elements(a, type) ((a)->size / sizeof(type))
#define util_dynarray_foreach(a, type, v) \
   for (type *v = (a)->data; v < (type *)((char *)(a)->data + (a)->size); v++)
struct rd_command_buffer {
   struct { VkResult record_result; bool runtime_rp_barrier; } vk;
   struct rd_render *render;
   bool render_continue;
   struct util_dynarray commands;
};
static void rd_set_error(void *vk, VkResult result) { *(VkResult *)vk = result; }
static struct rd_command *rd_command_append(struct rd_command_buffer *cmd, enum rd_command_type type)
{
   unsigned size = cmd->commands.size;
   cmd->commands.data = realloc(cmd->commands.data, size + sizeof(struct rd_command));
   assert(cmd->commands.data);
   struct rd_command *out = (void *)((char *)cmd->commands.data + size);
   *out = (struct rd_command) { .type = type };
   cmd->commands.size += sizeof(*out);
   return out;
}
static void rd_CmdPipelineBarrier2(VkCommandBuffer handle, const VkDependencyInfo *info)
{
   VK_FROM_HANDLE(rd_command_buffer, cmd, handle);
   if (!rd_dependency_has_effect(info))
      return;
    if (cmd->render)
       cmd->render->trailing_barrier = true;
   else if (info->memoryBarrierCount || info->bufferMemoryBarrierCount || info->imageMemoryBarrierCount)
       rd_command_append(cmd, RD_CMD_BARRIER);
}
#include "event_wait_under_test.h"

static void check(bool inside, bool inherited, bool local_set, bool reset, unsigned count)
{
   struct rd_event event[3] = {{0}, {1}, {2}};
   struct rd_render render = {.draws.size = 1};
   struct rd_command_buffer cmd = { .render_continue = inherited };
   VkEvent events[3] = {(VkEvent)(uintptr_t)&event[0], (VkEvent)(uintptr_t)&event[1],
                        (VkEvent)(uintptr_t)&event[2]};
   VkMemoryBarrier2 dependency = { .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                  .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
   VkDependencyInfo infos[3] = {{.memoryBarrierCount = 1, .pMemoryBarriers = &dependency},
                              {.memoryBarrierCount = 1, .pMemoryBarriers = &dependency},
                              {.memoryBarrierCount = 1, .pMemoryBarriers = &dependency}};
   if (local_set)
      for (unsigned i = 0; i < count; i++)
         rd_record_event(&cmd, RD_CMD_EVENT_SET, events[i]);
   if (inside) {
      cmd.render = &render;
      rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   }
   if (reset)
      rd_record_event(&cmd, RD_CMD_EVENT_RESET, events[0]);
   unsigned before = util_dynarray_num_elements(&cmd.commands, struct rd_command);
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, count, events, infos);
   /* A local RESET always blocks hoisting. With no local SET before the
    * render, the matching SET may be in an earlier command buffer. */
   bool accepted = !inherited && (!inside || !reset);
   assert((cmd.vk.record_result == VK_SUCCESS) == accepted);
   struct rd_command *commands = cmd.commands.data;
   if (!accepted) {
      assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == before);
   } else if (inside) {
      unsigned base = local_set ? count : 0;
      if (local_set)
         for (unsigned i = 0; i < count; i++)
            assert(commands[i].type == RD_CMD_EVENT_SET);
      for (unsigned i = 0; i < count; i++) {
         assert(commands[base + i].type == RD_CMD_EVENT_WAIT);
         assert(commands[base + i].event.event == &event[i]);
      }
       for (unsigned i = 0; i < count; i++)
          assert(commands[base + count + i].type == RD_CMD_BARRIER);
       assert(commands[base + 2 * count].type == RD_CMD_RENDER);
      assert(render.trailing_barrier);
   } else {
      assert(commands[before].type == RD_CMD_EVENT_WAIT);
      assert(commands[before + count].type == RD_CMD_BARRIER);
   }
   free(cmd.commands.data);
}
int main(void)
{
   check(true, false, true, false, 1);
   check(true, false, true, false, 2);
   check(true, false, true, false, 3);
   /* No local SET: trust an earlier command buffer in submission order. */
   check(true, false, false, false, 1);
   /* A local RESET without a preceding SET still blocks hoisting. */
   check(true, false, false, true, 1);
   check(true, false, true, true, 1);
   check(false, true, true, false, 1);
   check(false, false, false, false, 2);
   struct rd_event event = {0};
   struct rd_render render = {.draws.size = 1};
   struct rd_command_buffer cmd = { .render = &render };
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   VkEvent handle = (VkEvent)(uintptr_t)&event;
   VkDependencyInfo info = {0};
   rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
   assert(cmd.vk.record_result == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == 2);
   free(cmd.commands.data);
   /* A later alias must not move the wait past the first render execution.
    * Preserve both buffer/image dependencies and the next-draw barrier. */
   cmd = (struct rd_command_buffer) { .render = &render, .vk.runtime_rp_barrier = true };
   render.trailing_barrier = false;
   rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   VkBufferMemoryBarrier2 buffer = { .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT };
   VkImageMemoryBarrier2 image = { .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT };
   info = (VkDependencyInfo) { .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &buffer,
                              .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image };
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
   assert(cmd.vk.record_result == VK_SUCCESS && render.trailing_barrier);
   struct rd_command *records = cmd.commands.data;
   assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == 5);
   assert(records[0].type == RD_CMD_EVENT_SET);
   assert(records[1].type == RD_CMD_EVENT_WAIT);
   assert(records[2].type == RD_CMD_BARRIER && records[2].render_pass_barrier);
   assert(records[3].type == RD_CMD_RENDER && records[4].type == RD_CMD_RENDER);
   free(cmd.commands.data);
   /* Empty renders need no second draw-side flush; real previous barriers stay. */
   for (unsigned prior = 0; prior < 2; prior++) {
      render.draws.size = 0;
      render.trailing_barrier = prior;
      cmd = (struct rd_command_buffer) { .render = &render };
      rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
      rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
      rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
      assert(cmd.vk.record_result == VK_SUCCESS && render.trailing_barrier == (bool)prior);
      free(cmd.commands.data);
   }
   /* Zero-scope barriers are legal no-ops, unless layout/ownership changes. */
   buffer = (VkBufferMemoryBarrier2) {0};
   image = (VkImageMemoryBarrier2) {0};
   assert(!rd_dependency_has_effect(&info));
   image.newLayout = VK_IMAGE_LAYOUT_GENERAL;
   assert(rd_dependency_has_effect(&info));
   image.newLayout = image.oldLayout;
   buffer.dstQueueFamilyIndex = 1;
   assert(rd_dependency_has_effect(&info));
   buffer.dstQueueFamilyIndex = 0;
   render.trailing_barrier = false;
   cmd = (struct rd_command_buffer) { .render = &render };
   rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
   assert(cmd.vk.record_result == VK_SUCCESS && !render.trailing_barrier);
   assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == 3);
   free(cmd.commands.data);
   cmd = (struct rd_command_buffer) { .render = &render };
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
   assert(cmd.vk.record_result == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == 3);
   free(cmd.commands.data);
   return 0;
}
