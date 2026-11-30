# Radish load/store NONE audit

## Verdict

Full `VK_EXT_load_store_op_none` support is feasible in principle, but is not
proved by the current implementation. Do not advertise the extension. There is
no experimental enable flag. The implemented internal subset accepts color
`NONE` operations, routes them through bypass/sysmem, and retains their enums
across timestamp segmentation. Depth/stencil `NONE` is rejected during recording.
This subset is not a claim of extension support: Vulkan 1.1 applications cannot
legally request its enums without enabling the corresponding extension.

## Normative semantics and citations

Sources consulted: current docs.vulkan.org specification, 2026-11-30.

* [Extension description](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_load_store_op_none.html):
  STORE NONE avoids synchronization for unwritten attachments; LOAD NONE plus
  STORE NONE can preserve an attachment that is not accessed during rendering.
  EXT and KHR spellings alias the same enum values.
* [Load enum](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#VkAttachmentLoadOp):
  LOAD preserves initial values and uses attachment READ access. CLEAR and
  DONT_CARE use attachment WRITE access. NONE makes previous contents poison
  **inside the render pass**, and uses no access type because the image is not
  accessed by the load operation. It does not prohibit accesses by draws or
  resolves. Unlike DONT_CARE, it does not authorize an extra load-time write or
  destruction of backing memory.
* [Store enum](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#VkAttachmentStoreOp):
  NONE has no store-operation access if no values were written to the attachment
  during the render pass. If values were written, it is identical to DONT_CARE,
  including access semantics. DONT_CARE may discard earlier contents even if the
  current pass did not write. An implementation can omit the store in both
  cases; it cannot add an unwritten-attachment store under NONE.
* [Load operations](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#renderpass-load-operations)
  and [store operations](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#renderpass-store-operations):
  writes may read/write back other locations in the bound subresource, and may
  read-modify-write the other depth/stencil aspect when separate attachment
  aspect access is not supported. These permissions derive from an actual
  permitted write, not merely from binding an attachment. Feedback-loop
  attachments have stricter render-area bounds. Blanket claims that touching
  the other packed aspect is always illegal are therefore wrong.
* [Rendering attachment info](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#VkRenderingAttachmentInfo):
  resolve mode and store op are independent. NONE on the multisample source
  does not suppress resolving it. VUID-VkRenderingAttachmentInfo-loadOp-parameter
  and -storeOp-parameter require valid enum values;
  VUID-VkRenderingAttachmentInfo-imageView-06129/06130 constrain non-integer/integer color resolve modes;
  VUID-VkRenderingAttachmentInfo-imageView-06861 and
  VUID-VkRenderingAttachmentInfo-imageView-06862 constrain source/destination
  source samples and destination presence; imageView-06864 requires a
  single-sample destination. There is no NONE-specific ban on resolving.
* [Subpass description](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#VkSubpassDescription):
  VUID-VkSubpassDescription-loadOp-00846 (also
  VUID-VkSubpassDescription2-loadOp-00846) prohibits CLEAR when first use is
  input-only; it does **not** prohibit NONE. Reading initial poison is not a
  substitute for preserving defined input values. VUID-VkSubpassDescription-
  pResolveAttachments-00847/00848/00849/00850 constrain source presence,
  multisample source, single-sample destination and matching formats.
* [Attachment description](https://docs.vulkan.org/spec/latest/chapters/renderpass.html#VkAttachmentDescription):
  VUID-VkAttachmentDescription-format-06699 requires a defined initial layout
  for LOAD of color/depth; format-06700 is the stencil LOAD equivalent.
  VUID-VkAttachmentDescription-finalLayout-00843 forbids undefined/preinitialized
  final layouts. The corresponding Description2 VUIDs have the same suffixes.
  Unused attachments have no load/store operations, but their specified initial
  and final layout transitions still execute. Preserve attachments preserve
  contents across subpasses; they do not grant arbitrary load/store accesses.
* [Layout transitions](https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-image-layout-transitions):
  transitions are separate potential read/write operations; NONE does not cancel
  them. A matching defined old layout preserves contents; UNDEFINED may discard.
  VUID-VkImageMemoryBarrier2-oldLayout-01197 requires the correct old layout
  (or UNDEFINED); newLayout-01198 prohibits undefined/preinitialized new layouts.
  VUID-vkCmdBeginRenderPass-initialLayout-00900 requires the initial layout to
  match when not UNDEFINED (BeginRenderPass2: initialLayout-03100).
  Dynamic-rendering layout VUIDs vkCmdBeginRendering-pRenderingInfo-09588,
  -09590, -09592 apply when depth, stencil, color views are accessed;
  -09589, -09591, -09593 cover resolve destinations.

The no-access rule and unwritten-memory preservation are normative enum/chapter
text, **not dedicated NONE VUIDs**. VUIDs constrain application usage; inventing a
NONE-specific VUID for an implementation's extra copy would be misleading.
An extra read/store is legal only if justified by another actual access with
the necessary ordering/access semantics (for example a resolve or a permitted
packed-aspect read-modify-write), not simply because poison allows arbitrary
values inside the render pass.

## Source audit (function names are stable; line numbers move)

* `rd_render_attachment`: previously copied enums without validation. Now validates
  known enums and rejects depth/stencil NONE. Null views remain ignored. Runtime
  `vk_render_pass.c:348-351` retains the application's enums; Radish uses the
  common render-pass-to-dynamic-rendering lowering, not separate native load ops.
* `rd_CmdBeginRendering` load-op clears: only equality to CLEAR creates draws.
  NONE already causes no clear. Explicit `rd_render_add_clear` writes and later
  ordinary draw writes remain legal with NONE.
* `rd_execute_render_direct`, `rd_gfx_sysmem_prep`, `rd_gfx_draw`: bypass binds
  attachments and draws directly into them. There is no explicit attachment load
  or store and no DONT_CARE discard. Initial values may remain physically present
  under LOAD NONE: these values are poison for render-pass use, so this is legal.
  Color masks and rasterizer discard control draw writes. End cache flushes make
  actual dirty writes available; merely binding an unused color target does not
  authorize an extra write. BO relocation/access bookkeeping is not itself a GPU
  memory access. Hardware confirmation of disabled-output/cache behavior remains
  necessary before claiming full conformance.
* `rd_execute_render` timestamp splitting previously forced STORE on each
  intermediate attachment and LOAD after any preceding draws. An unwritten
  NONE attachment in a pass drawing another target could then get an illegal
  GMEM/scratch access. Color NONE enums now survive segmentation and every such
  segment selects bypass. Bypass already retains writes, so no intermediate
  save/restore is needed. Other operations retain their existing behavior.
* `rd_execute_render_gmem_supported` now excludes any live color NONE attachment.
  `rd_execute_render_gmem` loads only LOAD and stores only STORE, **except** that
  the edge-tile `preserve` condition also restores a whole tile for non-LOAD ops.
  A pass with NONE/NONE and no writes to that target can therefore read backing
  memory unnecessarily. For LOAD NONE/STORE STORE an edge restore may instead be
  justifiable as preservation for the permitted store; this narrower argument
  does not prove the complete extension. Routing all color NONE to bypass avoids
  needing such an argument or dynamic attachment-write tracking.
* `rd_execute_render_gmem_pair`: its producer load requires LOAD or CLEAR, its
  producer store requires STORE unless the render-pass attachment is DONT_CARE,
  and its consumer requires LOAD/STORE. It cannot select the implemented NONE
  subset. `rd_gmem_tag_subpass` intentionally does not broaden `gmem_discard` to
  STORE NONE: the producer may be unwritten.
* `rd_execute_render_tiled_ds`: the incoming copy loads the entire packed texel
  if either aspect loads **or** an aspect is absent, even in an empty render.
  Thus an otherwise unused NONE/NONE aspect can be read without any permitted
  write to justify packed-aspect preservation. Final copy-back only enables
  STORE aspects (single-sample D24S8 byte masks); a mixed LOAD/STORE aspect may
  legally require cross-aspect read-modify-write, so not every such copy is a
  blocker. Multisample packed copy-back uses the full texel mask. Internal
  feedback barriers copy all present aspects regardless of whether any actual
  depth/stencil write occurred. None of these unconditional operations proves
  unwritten NONE preservation/no-access. The conservative recording rejection
  keeps this uncertainty out of the accepted subset.
* `rd_copy_texels`, `rd_resolve_view`, `rd_execute_blit` create internal
  LOAD/STORE color renders. Their copies/blits/resolves are authorized by the
  originating operation, not by the source attachment's store enum.
  `rd_render_resolves` operates independently of load/store and still resolves
  color NONE sources. It currently handles only color resolves; advertising
  load/store NONE would not magically validate other resolve limitations.
* `rd_execute_render_layers` and `rd_execute_render_pass` multiview replay copy
  attachment state unchanged. NONE selection therefore survives each replay.
  `rd_render_batch_supported` excludes DS and resolves; accepted bypass batches
  have the same no-explicit-load/store property.
* `rd_private.h` attachment state contains view, resolve/mode, load, store,
  clear, but no actual-read/actual-write history or original render-pass-wide
  NONE intent. `vk_render_pass.c:1949-1994,2086-2140` can replace intermediate
  subpass ops with LOAD/STORE. Avoiding unwritten NONE accesses across an entire
  legacy render pass needs original per-aspect/per-view intent and liveness, or
  persistent private backing. The common runtime's comment that extra STORE
  should be harmless is not a proof for this driver/extension.

## Safe route to full support

Keep original render-pass/per-aspect NONE intent available through subpass and
timestamp lowering. Avoid accessing unused aspects; retain active DS state in
private tiled storage across segments. Load only when authorized by an actual
read/LOAD, and publish only actual writes needed for STORE or feedback. For
packed DS, distinguish permitted read-modify-write from unconditionally copying
an unwritten attachment; validate single- and multisample masks. Skip empty DS
passes. Use bypass for NONE color targets unless tile-boundary accesses can be
proved within the application's permitted access/synchronization scopes.
Pipeline "may write" alone is insufficient to justify STORE NONE accesses when
all fragments are discarded, tests fail, or indirect counts are zero.

Focused host tests cover the enum/aspect policy, live/null color selection,
non-advertisement, and preservation of NONE through timestamp segmentation.
Still needed: hardware sentinel tests for unused color and packed DS aspects,
LOAD/NONE read-only passes, zero/indirect/rejected-fragment draws, partial render
areas, resolves, feedback, multiview/layers and multi-subpass preservation, plus
appropriate synchronization validation. No phone or benchmark was accessed.
