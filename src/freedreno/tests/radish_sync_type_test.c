/* SPDX-License-Identifier: MIT */
/* Test the extracted sync-type acceptance policy without kernel ioctls. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum {
   VK_SYNC_FEATURE_BINARY = 1 << 0,
   VK_SYNC_FEATURE_TIMELINE = 1 << 1,
   VK_SYNC_FEATURE_GPU_WAIT = 1 << 2,
   VK_SYNC_FEATURE_CPU_WAIT = 1 << 4,
   VK_SYNC_FEATURE_CPU_RESET = 1 << 5,
   VK_SYNC_FEATURE_CPU_SIGNAL = 1 << 6,
   VK_SYNC_FEATURE_WAIT_PENDING = 1 << 8,
};
struct vk_sync_type {
   uint32_t features;
   void (*init)(void), (*finish)(void), (*signal)(void), (*reset)(void), (*wait_many)(void);
};
static void callback(void) { }
#include "sync_type_under_test.h"

int main(void)
{
   const uint32_t required[] = {
      VK_SYNC_FEATURE_BINARY, VK_SYNC_FEATURE_GPU_WAIT, VK_SYNC_FEATURE_CPU_WAIT,
      VK_SYNC_FEATURE_CPU_RESET, VK_SYNC_FEATURE_CPU_SIGNAL, VK_SYNC_FEATURE_WAIT_PENDING,
   };
   struct vk_sync_type type = {
      .init = callback, .finish = callback, .signal = callback,
      .reset = callback, .wait_many = callback,
   };
   assert(!rd_sync_type_usable(NULL));
   assert(!rd_sync_type_usable(&type));
   for (unsigned i = 0; i < sizeof(required) / sizeof(required[0]); i++)
      type.features |= required[i];
   assert(rd_sync_type_usable(&type));
   type.features |= VK_SYNC_FEATURE_TIMELINE;
   assert(rd_sync_type_usable(&type));
   for (unsigned i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
      type.features ^= required[i];
      assert(!rd_sync_type_usable(&type));
      type.features ^= required[i];
   }
#define MISSING(field) do { type.field = NULL; assert(!rd_sync_type_usable(&type)); type.field = callback; } while (0)
   MISSING(init);
   MISSING(finish);
   MISSING(signal);
   MISSING(reset);
   MISSING(wait_many);
#undef MISSING
   assert(rd_sync_type_usable(&type));
   return 0;
}
