/* SPDX-License-Identifier: MIT */
/* Deterministic clock/condition mocks test the actual execution loop. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <vulkan/vulkan_core.h>
enum rd_command_type { RD_CMD_EVENT_SET, RD_CMD_EVENT_RESET, RD_CMD_EVENT_WAIT };
struct rd_event { bool signaled; int mutex, condition; };
struct rd_device { struct { bool lost; } vk; };
struct rd_event_command { struct rd_event *event; };
enum { thrd_success, thrd_timedout, thrd_error };
static int64_t now;
static unsigned wakes, signal_after;
static int wait_result;
static struct rd_event *waiting;
static int64_t os_time_get_nano(void) { return now; }
#define vk_device_is_lost(vk) ((vk)->lost)
#define vk_device_check_status(vk) ((vk)->lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS)
#define vk_device_set_lost(vk, message) ((vk)->lost = true, VK_ERROR_DEVICE_LOST)
#define mtx_lock(...) ((void)0)
#define mtx_unlock(...) ((void)0)
#define cnd_broadcast(...) ((void)0)
static int cnd_timedwait(int *condition, int *mutex, const struct timespec *deadline)
{
   (void)condition; (void)mutex;
   assert(deadline->tv_nsec >= 0 && deadline->tv_nsec < 1000000000);
   now += 1000000000ll;
   if (++wakes == signal_after) waiting->signaled = true;
   return wait_result;
}
#include "audit_event_under_test.h"
int main(void)
{
   struct rd_device device = {0};
   struct rd_event event = {0};
   struct rd_event_command command = { .event = &event };
   waiting = &event;
   assert(rd_execute_event(&device, RD_CMD_EVENT_SET, &command) == VK_SUCCESS);
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_SUCCESS && !wakes);
   assert(rd_execute_event(&device, RD_CMD_EVENT_RESET, &command) == VK_SUCCESS);
   signal_after = 3;
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_SUCCESS && wakes == 3);
   event.signaled = false; now = 0; wakes = 0; signal_after = 0;
   /* Even repeated successful/spurious wakes cannot renew the deadline. */
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_ERROR_DEVICE_LOST);
   assert(device.vk.lost && wakes == 5);
   device.vk.lost = false; now = 0; wakes = 0; wait_result = thrd_timedout;
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_ERROR_DEVICE_LOST);
   assert(device.vk.lost && wakes == 5);
   wakes = 0;
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_ERROR_DEVICE_LOST && !wakes);
   device.vk.lost = false; now = 0; wait_result = thrd_error;
   assert(rd_execute_event(&device, RD_CMD_EVENT_WAIT, &command) == VK_ERROR_UNKNOWN);
   return 0;
}
