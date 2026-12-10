/* GPU-free behavioral tests of the production query-results implementation. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan_core.h>

struct rd_device { struct { bool lost; } vk; };
struct rd_query_slot { uint64_t values[11]; bool available; };
struct rd_query_pool {
   struct { uint32_t query_count; VkQueryType query_type; VkQueryPipelineStatisticFlags pipeline_statistics; } vk;
   uint32_t value_count;
   int mutex, condition;
   struct rd_query_slot slots[3];
};
enum { thrd_success, thrd_timedout, thrd_error };
#define mtx_lock(...) ((void)0)
#define mtx_unlock(...) ((void)0)
#define vk_device_is_lost(vk) ((vk)->lost)
#define vk_device_check_status(vk) ((vk)->lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS)
static struct rd_query_slot *waiting_slot;
static struct rd_device *waiting_device;
static unsigned wake_count, signal_after, lose_after;
static int wait_error;
static int cnd_timedwait(int *condition, int *mutex, const struct timespec *deadline)
{
   (void)condition; (void)mutex;
   assert(deadline->tv_nsec >= 0 && deadline->tv_nsec < 1000000000);
   wake_count++;
   if (wake_count == signal_after)
      waiting_slot->available = true;
   if (wake_count == lose_after)
      waiting_device->vk.lost = true;
   return wait_error ? thrd_error : thrd_timedout;
}
#include "query_results_under_test.h"

int main(void)
{
   struct rd_device device = {0};
   struct rd_query_pool pool = {
      .vk = { .query_count = 3, .query_type = VK_QUERY_TYPE_OCCLUSION },
      .value_count = 1,
   };
   pool.slots[0].values[0] = UINT64_C(0x123456789abcdef0);
   pool.slots[0].available = true;
   pool.slots[1].values[0] = 7;
   uint64_t words[6];
   for (unsigned i = 0; i < 6; i++) words[i] = UINT64_MAX;
   VkQueryResultFlags wide_avail = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
   assert(rd_query_results(&device, &pool, 0, 2, sizeof(words), words, 24, wide_avail) == VK_NOT_READY);
   assert(words[0] == UINT64_C(0x123456789abcdef0) && words[1] == 1);
   assert(words[2] == UINT64_MAX && words[3] == UINT64_MAX && words[4] == 0 && words[5] == UINT64_MAX);
   assert(rd_query_results(&device, &pool, 0, 2, 39, words, 24, wide_avail) == VK_ERROR_UNKNOWN);
   assert(rd_query_results(&device, &pool, 2, 2, sizeof(words), words, 24, wide_avail) == VK_ERROR_UNKNOWN);
   assert(rd_query_results(&device, &pool, 1, 1, sizeof(words), words, 0,
                           wide_avail | VK_QUERY_RESULT_PARTIAL_BIT) == VK_SUCCESS);
   assert(words[0] == 7 && words[1] == 0);
   waiting_slot = &pool.slots[1];
   waiting_device = &device;
   signal_after = 3;
   assert(rd_query_results(&device, &pool, 1, 1, sizeof(words), words, 0,
                           wide_avail | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS);
   assert(wake_count == 3 && words[0] == 7 && words[1] == 1);
   pool.slots[1].available = false;
   wake_count = 0; signal_after = 0; lose_after = 2;
   assert(rd_query_results(&device, &pool, 1, 1, sizeof(words), words, 0,
                           VK_QUERY_RESULT_WAIT_BIT) == VK_ERROR_DEVICE_LOST);
   assert(wake_count == 2);
   device.vk.lost = false;
   wake_count = 0; lose_after = 0; wait_error = 1;
   assert(rd_query_results(&device, &pool, 1, 1, sizeof(words), words, 0,
                           VK_QUERY_RESULT_WAIT_BIT) == VK_ERROR_UNKNOWN);
   pool.vk.query_type = VK_QUERY_TYPE_PIPELINE_STATISTICS;
   pool.vk.pipeline_statistics = (1u << 0) | (1u << 10);
   pool.value_count = 2;
   pool.slots[0].values[10] = 42;
   uint32_t stats[3] = {0};
   assert(rd_query_results(&device, &pool, 0, 1, sizeof(stats), stats, 0,
                           VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS);
   assert(stats[0] == UINT32_C(0x9abcdef0) && stats[1] == 42 && stats[2] == 1);
   return 0;
}
