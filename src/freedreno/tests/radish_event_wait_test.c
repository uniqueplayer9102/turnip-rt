/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(uintptr_t)(handle)
struct rd_event { unsigned id; };
struct rd_render { bool trailing_barrier; };
enum rd_command_type { RD_CMD_RENDER, RD_CMD_BARRIER, RD_CMD_EVENT_SET, RD_CMD_EVENT_RESET, RD_CMD_EVENT_WAIT };
struct rd_command {
   enum rd_command_type type;
   struct rd_render *render;
   struct { struct rd_event *event; } event;
};
struct util_dynarray { void *data; unsigned size; };
#define util_dynarray_num_elements(a, type) ((a)->size / sizeof(type))
#define util_dynarray_foreach(a, type, v) \
   for (type *v = (a)->data; v < (type *)((char *)(a)->data + (a)->size); v++)
struct rd_command_buffer {
   struct { VkResult record_result; } vk;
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
   (void)info;
   if (cmd->render)
      cmd->render->trailing_barrier = true;
   else
      rd_command_append(cmd, RD_CMD_BARRIER);
}
#include "event_wait_under_test.h"

static void check(bool inside, bool inherited, bool local_set, bool reset, unsigned count)
{
   struct rd_event event[2] = {{0}, {1}};
   struct rd_render render = {0};
   struct rd_command_buffer cmd = { .render_continue = inherited };
   VkEvent events[2] = {(VkEvent)(uintptr_t)&event[0], (VkEvent)(uintptr_t)&event[1]};
   VkDependencyInfo infos[2] = {{0}, {0}};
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
   bool accepted = !inherited && (!inside || (local_set && !reset));
   assert((cmd.vk.record_result == VK_SUCCESS) == accepted);
   struct rd_command *commands = cmd.commands.data;
   if (!accepted) {
      assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == before);
   } else if (inside) {
      for (unsigned i = 0; i < count; i++) {
         assert(commands[i].type == RD_CMD_EVENT_SET);
         assert(commands[count + i].type == RD_CMD_EVENT_WAIT);
         assert(commands[count + i].event.event == &event[i]);
      }
      assert(commands[2 * count].type == RD_CMD_RENDER);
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
   check(true, false, false, false, 1);
   check(true, false, true, true, 1);
   check(false, true, true, false, 1);
   check(false, false, false, false, 2);
   struct rd_event event = {0};
   struct rd_render render = {0};
   struct rd_command_buffer cmd = { .render = &render };
   rd_command_append(&cmd, RD_CMD_RENDER)->render = &render;
   VkEvent handle = (VkEvent)(uintptr_t)&event;
   VkDependencyInfo info = {0};
   rd_record_event(&cmd, RD_CMD_EVENT_SET, handle);
   rd_CmdWaitEvents2((VkCommandBuffer)(uintptr_t)&cmd, 1, &handle, &info);
   assert(cmd.vk.record_result == VK_ERROR_FEATURE_NOT_PRESENT);
   assert(util_dynarray_num_elements(&cmd.commands, struct rd_command) == 2);
   free(cmd.commands.data);
   return 0;
}
