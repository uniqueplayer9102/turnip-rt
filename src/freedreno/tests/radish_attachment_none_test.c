#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

struct rd_render_attachment {
   void *view;
   VkAttachmentLoadOp load;
   VkAttachmentStoreOp store;
   bool load_none, store_none;
};
struct rd_render {
   unsigned color_count;
   struct rd_render_attachment color[8];
   bool sysmem_none;
};
#include "attachment_none_under_test.h"

int main(void)
{
   const VkAttachmentLoadOp loads[] = { VK_ATTACHMENT_LOAD_OP_LOAD,
      VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      VK_ATTACHMENT_LOAD_OP_NONE_KHR };
   const VkAttachmentStoreOp stores[] = { VK_ATTACHMENT_STORE_OP_STORE,
      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_NONE_KHR };
   for (unsigned l = 0; l < 4; l++) {
      for (unsigned s = 0; s < 3; s++) {
         bool none = l == 3 || s == 2;
         assert(rd_attachment_ops_supported(loads[l], stores[s], false));
         assert(rd_attachment_ops_supported(loads[l], stores[s], true) == !none);
         struct rd_render render = { .color_count = 2,
            .color[1] = { &render, loads[l], stores[s], l == 3, s == 2 } };
         assert(rd_render_color_none(&render) == none);
         render.color[1] = (struct rd_render_attachment){ 0 };
         render.sysmem_none = true;
         assert(rd_render_color_none(&render));
         render.sysmem_none = false;
         assert(!rd_render_color_none(&render));
         render.color[1] = (struct rd_render_attachment){
            &render, loads[l], stores[s], l == 3, s == 2 };
         render.color[1].view = NULL;
         assert(!rd_render_color_none(&render));
      }
   }
   assert(!rd_attachment_ops_supported((VkAttachmentLoadOp)99, stores[0], false));
   assert(!rd_attachment_ops_supported(loads[0], (VkAttachmentStoreOp)99, false));
   puts("ATTACHMENT_NONE PASS: color bypass only; depth/stencil and invalid enums rejected");
   return 0;
}
