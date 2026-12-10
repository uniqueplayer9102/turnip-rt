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

/* Compare the production copy routine with a byte-level reference for all
 * availability combinations, result widths, and representative statistics
 * masks. Guard bytes make overwrites (including stride padding) observable. */
static void
reference_store(uint8_t *dst, uint64_t value, unsigned width)
{
   if (width == 4) {
      uint32_t v = (uint32_t)value;
      memcpy(dst, &v, sizeof(v));
   } else {
      memcpy(dst, &value, sizeof(value));
   }
}

static void
query_matrix(void)
{
   struct rd_device device = {0};
   struct rd_query_pool pool = { .vk.query_count = 3 };
   const uint32_t masks[] = {1, 1u << 10, 0x401, 0x555, 0x7ff};
   unsigned cases = 0;
   for (unsigned kind = 0; kind < 3; kind++) {
      pool.vk.query_type = kind == 0 ? VK_QUERY_TYPE_OCCLUSION :
                           kind == 1 ? VK_QUERY_TYPE_TIMESTAMP : VK_QUERY_TYPE_PIPELINE_STATISTICS;
      unsigned mask_count = kind == 2 ? sizeof(masks) / sizeof(masks[0]) : 1;
      for (unsigned m = 0; m < mask_count; m++) {
         uint32_t mask = kind == 2 ? masks[m] : 1;
         pool.vk.pipeline_statistics = mask;
         pool.value_count = (unsigned)__builtin_popcount(mask);
         for (unsigned i = 0; i < 3; i++)
            for (unsigned bit = 0; bit < 11; bit++)
               pool.slots[i].values[bit] = UINT64_C(0xfedcba9876540000) + 0x100 * i + bit;
         for (unsigned availability = 0; availability < 8; availability++) {
            for (unsigned i = 0; i < 3; i++)
               pool.slots[i].available = !!(availability & (1u << i));
            for (unsigned width = 4; width <= 8; width += 4)
               for (unsigned with_availability = 0; with_availability < 2; with_availability++)
                  for (unsigned partial = 0; partial < (kind == 1 ? 1u : 2u); partial++)
                     for (unsigned first = 0; first <= 3; first++)
                        for (unsigned count = 0; count <= 3 - first; count++)
                           for (unsigned padding = 0; padding < 3; padding++) {
                              VkQueryResultFlags flags = (width == 8 ? VK_QUERY_RESULT_64_BIT : 0) |
                                 (with_availability ? VK_QUERY_RESULT_WITH_AVAILABILITY_BIT : 0) |
                                 (partial ? VK_QUERY_RESULT_PARTIAL_BIT : 0);
                              size_t one = (pool.value_count + with_availability) * width;
                              size_t stride = one + padding * width;
                              size_t required = count ? (count - 1) * stride + one : 0;
                              uint8_t actual[512], expected[512];
                              assert(required + 2 <= sizeof(actual));
                              memset(actual, 0xa5, sizeof(actual));
                              memcpy(expected, actual, sizeof(actual));
                              VkResult status = VK_SUCCESS;
                              for (unsigned i = 0; i < count; i++) {
                                 struct rd_query_slot *slot = &pool.slots[first + i];
                                 uint8_t *dst = expected + 1 + i * stride;
                                 if (slot->available || partial) {
                                    unsigned word = 0;
                                    for (unsigned bit = 0; bit < 11; bit++)
                                       if (mask & (1u << bit))
                                          reference_store(dst + word++ * width, slot->values[bit], width);
                                 } else {
                                    status = VK_NOT_READY;
                                 }
                                 if (with_availability)
                                    reference_store(dst + pool.value_count * width, slot->available, width);
                              }
                              VkResult got = rd_query_results(&device, &pool, first, count,
                                                              required, actual + 1, stride, flags);
                              assert(got == status);
                              assert(!memcmp(actual, expected, sizeof(actual)));
                              if (required) {
                                 memset(actual, 0xa5, sizeof(actual));
                                 assert(rd_query_results(&device, &pool, first, count, required - 1,
                                                         actual + 1, stride, flags) == VK_ERROR_UNKNOWN);
                                 for (unsigned i = 0; i < sizeof(actual); i++)
                                    assert(actual[i] == 0xa5);
                              }
                              cases++;
                           }
         }
      }
   }
   assert(cases > 10000);
}

int main(void)
{
   query_matrix();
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
