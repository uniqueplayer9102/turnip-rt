#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <vulkan/vulkan_core.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
struct vk_render_pass_attachment {
   VkImageAspectFlags aspects;
   uint32_t view_mask;
   VkAttachmentLoadOp load_op, stencil_load_op;
   VkAttachmentStoreOp store_op, stencil_store_op;
};
struct vk_subpass_attachment { uint32_t attachment; };
struct vk_subpass {
   uint32_t color_count;
   struct vk_subpass_attachment *color_attachments;
};
struct vk_render_pass {
   uint32_t attachment_count;
   struct vk_render_pass_attachment *attachments;
   struct vk_subpass *subpasses;
};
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

static void test_render_pass_none(void)
{
   struct vk_render_pass_attachment attachments[] = {
      { .aspects = VK_IMAGE_ASPECT_COLOR_BIT, .view_mask = 1,
        .load_op = VK_ATTACHMENT_LOAD_OP_LOAD, .store_op = VK_ATTACHMENT_STORE_OP_STORE },
      /* Unused descriptions have no attachment operations, even with NONE. */
      { .aspects = VK_IMAGE_ASPECT_COLOR_BIT, .view_mask = 0,
        .load_op = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .store_op = VK_ATTACHMENT_STORE_OP_NONE_KHR },
      { .aspects = VK_IMAGE_ASPECT_COLOR_BIT, .view_mask = 1,
        .load_op = VK_ATTACHMENT_LOAD_OP_LOAD, .store_op = VK_ATTACHMENT_STORE_OP_STORE },
   };
   struct vk_subpass_attachment references[] = { {0}, {2} };
   struct vk_subpass subpasses[] = {
      { .color_count = 2, .color_attachments = references },
   };
   struct vk_render_pass pass = {
      .attachment_count = 3, .attachments = attachments, .subpasses = subpasses,
   };
   struct rd_render render = {0};
   assert(rd_render_pass_none(&render, NULL, 0));

   render.color_count = 2;
   render.color[0].view = render.color[1].view = &render;
   assert(rd_render_pass_none(&render, &pass, 0));
   assert(!render.sysmem_none && !render.color[0].load_none &&
          !render.color[0].store_none && !render.color[1].load_none &&
          !render.color[1].store_none);

   /* Policy follows attachment indices, not view identity or lowered enums. */
   attachments[0].load_op = VK_ATTACHMENT_LOAD_OP_NONE_KHR;
   attachments[2].store_op = VK_ATTACHMENT_STORE_OP_NONE_KHR;
   assert(rd_render_pass_none(&render, &pass, 0));
   assert(render.sysmem_none && render.color[0].load_none &&
          !render.color[0].store_none && !render.color[1].load_none &&
          render.color[1].store_none);

   /* Depth and stencil NONE remain unsupported, including input-only use. */
   attachments[0].aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
   assert(!rd_render_pass_none(&render, &pass, 0));
   attachments[0].aspects = VK_IMAGE_ASPECT_STENCIL_BIT;
   attachments[0].load_op = VK_ATTACHMENT_LOAD_OP_LOAD;
   attachments[0].stencil_store_op = VK_ATTACHMENT_STORE_OP_NONE_KHR;
   assert(!rd_render_pass_none(&render, &pass, 0));
}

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
            .color[1] = { .view = &render, .load = loads[l], .store = stores[s] } };
         assert(rd_render_color_none(&render) == none);
         /* Original render-pass NONE policy must survive lowered LOAD/STORE
          * enums, even when this particular attachment has no such enum. */
         render.color[1].load_none = true;
         assert(rd_render_color_none(&render));
         render.color[1].load_none = false;
         render.color[1].store_none = true;
         assert(rd_render_color_none(&render));
         render.color[1].store_none = false;
         render.color[1].view = NULL;
         assert(!rd_render_color_none(&render));
         /* A legacy pass can require sysmem because of a different color
          * attachment, including an input-only one. */
         render.sysmem_none = true;
         assert(rd_render_color_none(&render));
      }
   }
   test_render_pass_none();
   assert(!rd_attachment_ops_supported((VkAttachmentLoadOp)99, stores[0], false));
   assert(!rd_attachment_ops_supported(loads[0], (VkAttachmentStoreOp)99, false));
   puts("ATTACHMENT_NONE PASS: dynamic/legacy color policy, unused attachments, depth/stencil and invalid enums");
   return 0;
}
