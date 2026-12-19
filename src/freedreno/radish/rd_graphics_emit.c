#include "rd_graphics_internal.h"
#include "rd_graphics_helpers.h"

/* --- emission ------------------------------------------------------------- */

void
rd_event(struct fd_ringbuffer *ring, struct rd_device *device, enum vgt_event_type evt,
         bool timestamp)
{
   OUT_PKT7(ring, CP_EVENT_WRITE, timestamp ? 4 : 1);
   OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(evt));
   if (timestamp) {
      OUT_RELOC(ring, device->control, 64, 0, 0);
      OUT_RING(ring, 0);
   }
}

void
rd_gfx_restore(struct fd_ringbuffer *ring, struct rd_device *device)
{
   OUT_PKT7(ring, CP_SET_RENDER_MODE, 5);
   OUT_RING(ring, CP_SET_RENDER_MODE_0_MODE(BYPASS));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);

   OUT_PKT4(ring, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0x00000012);
   OUT_WFI5(ring);

   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, 0xfffff);
   OUT_PKT4(ring, REG_A5XX_PC_RESTART_INDEX, 1);
   OUT_RING(ring, 0xffffffff);
   OUT_PKT4(ring, REG_A5XX_PC_RASTER_CNTL, 1);
   OUT_RING(ring, 0x00000012);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POINT_MINMAX, 2);
   OUT_RING(ring, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
   OUT_RING(ring, A5XX_GRAS_SU_POINT_SIZE(0.5f));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_VS_CONFIG_MAX_CONST, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_FS_CONFIG_MAX_CONST, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E292, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000044);
   OUT_PKT4(ring, REG_A5XX_RB_DBG_ECO_CNTL, 1);
   OUT_RING(ring, rd_rb_debug_eco_cntl(device));
   OUT_PKT4(ring, REG_A5XX_VFD_MODE_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001f);
   OUT_PKT4(ring, REG_A5XX_SP_MODE_CNTL, 1);
   OUT_RING(ring, 0x0000001e);
   OUT_PKT4(ring, REG_A5XX_SP_DBG_ECO_CNTL, 1);
   OUT_RING(ring, 0x40000800);
   OUT_PKT4(ring, REG_A5XX_TPL1_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000544);
   OUT_PKT4(ring, REG_A5XX_HLSQ_TIMEOUT_THRESHOLD_0, 2);
   OUT_RING(ring, 0x00000080);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_DBG_ECO_CNTL, 1);
   OUT_RING(ring, 0x00000400);
   OUT_PKT4(ring, REG_A5XX_HLSQ_MODE_CNTL, 1);
   OUT_RING(ring, 0x00000001);
   OUT_PKT4(ring, REG_A5XX_VPC_MODE_CNTL, 1);
   OUT_RING(ring, 0);

   OUT_PKT7(ring, CP_SET_DRAW_STATE, 3);
   OUT_RING(ring, CP_SET_DRAW_STATE__0_COUNT(0) | CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS |
                  CP_SET_DRAW_STATE__0_GROUP_ID(0));
   OUT_RING(ring, CP_SET_DRAW_STATE__1_ADDR_LO(0));
   OUT_RING(ring, CP_SET_DRAW_STATE__2_ADDR_HI(0));

   OUT_PKT4(ring, REG_A5XX_GRAS_SC_BIN_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_FS_PRIMITIVEID_CNTL, 1);
   OUT_RING(ring, 0x000000ff);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_OVERRIDE, 1);
   OUT_RING(ring, A5XX_VPC_SO_OVERRIDE_SO_DISABLE);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_BASE(0), 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_FLUSH_BASE(0), 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_GS_PARAM, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_HS_PARAM, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_TP_FS_ROTATION_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E004, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_LAYERED, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUF_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(0), 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_PC_GS_LAYERED, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5AB, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5C2, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_BASE(1), 3);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(1), 6);
   for (unsigned i = 0; i < 6; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(2), 6);
   for (unsigned i = 0; i < 6; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_SO_BUFFER_OFFSET(3), 3);
   for (unsigned i = 0; i < 3; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_UNKNOWN_E5DB, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_HS_CTRL_REG0, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_GS_CTRL_REG0, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_VS_TEX_COUNT, 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_TPL1_FS_TEX_COUNT, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   static const uint32_t unknown[] = {
      REG_A5XX_UNKNOWN_E7C0, REG_A5XX_UNKNOWN_E7C5, REG_A5XX_UNKNOWN_E7CA,
      REG_A5XX_UNKNOWN_E7CF, REG_A5XX_UNKNOWN_E7D4, REG_A5XX_UNKNOWN_E7D9,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(unknown); i++) {
      OUT_PKT4(ring, unknown[i], 3);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
      OUT_RING(ring, 0);
   }
   OUT_PKT4(ring, REG_A5XX_RB_CLEAR_CNTL, 1);
   OUT_RING(ring, 0);
}

static void
rd_gfx_shader_obj(struct fd_ringbuffer *ring, const struct rd_gfx_shader *s, uint32_t reg)
{
   OUT_PKT4(ring, reg, 6);
   OUT_RELOC(ring, s->bo, 0, 0, 0);
   OUT_RING(ring, 0); /* PVT_MEM_PARAM: no private memory */
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
}

static void
rd_gfx_load_shader(struct fd_ringbuffer *ring, const struct rd_gfx_shader *s,
                   enum a4xx_state_block sb, unsigned instrlen)
{
   OUT_PKT7(ring, CP_LOAD_STATE4, 3);
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(0) | CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) | CP_LOAD_STATE4_0_NUM_UNIT(instrlen));
   OUT_RELOC(ring, s->bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER), 0);
}

static inline uint32_t
rd_next_regid(uint32_t reg, uint32_t increment)
{
   return VALIDREG(reg) ? reg + increment : regid(63, 0);
}

/* fd5_program_emit for VS + FS. Returns the VPC stride (max_loc). */
static unsigned
rd_gfx_program(struct fd_ringbuffer *ring, const struct rd_gfx_pipeline *gfx, bool binning)
{
   static const struct ir3_shader_variant binning_fs = {0};
   const struct rd_gfx_shader *vshader = binning ? &gfx->vs_binning : &gfx->vs;
   const struct ir3_shader_variant *vs = vshader->v;
   const struct ir3_shader_variant *fs = binning ? &binning_fs : gfx->fs.v;
   /* Both VS passes use the non-binning constant layout. */
   unsigned vs_constlen = gfx->vs.v->constlen / 4, fs_constlen = fs->constlen / 4;
   unsigned vs_instrlen = vs->instrlen, fs_instrlen = fs->instrlen;
   if (vs_instrlen + fs_instrlen > 64) {
      if (fs_instrlen < 64)
         vs_instrlen = 0;
      else if (vs_instrlen < 64)
         fs_instrlen = 0;
      else
         vs_instrlen = fs_instrlen = 0;
   }
   unsigned vs_constoff = 0, fs_constoff = vs_constlen;
   unsigned vs_instroff = 0, fs_instroff = 64 - fs_instrlen;
   enum a3xx_threadsize fssz = fs->info.double_threadsize ? FOUR_QUADS : TWO_QUADS;

   uint32_t pos_regid = ir3_find_output_regid(vs, VARYING_SLOT_POS);
   uint32_t psize_regid = ir3_find_output_regid(vs, VARYING_SLOT_PSIZ);
   uint32_t vertex_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);
   uint32_t instance_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_INSTANCE_ID);
   uint32_t color_regid[8];
   for (unsigned i = 0; i < 8; i++)
      color_regid[i] = fs->color0_mrt ? ir3_find_output_regid(fs, FRAG_RESULT_COLOR) :
                                        ir3_find_output_regid(fs, FRAG_RESULT_DATA0 + i);
   uint32_t samp_id_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_ID);
   uint32_t samp_mask_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_MASK_IN);
   uint32_t face_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRONT_FACE);
   uint32_t coord_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRAG_COORD);
   uint32_t zwcoord_regid = rd_next_regid(coord_regid, 2);
   uint32_t ij_regid[IJ_COUNT];
   for (unsigned i = 0; i < IJ_COUNT; i++)
      ij_regid[i] = ir3_find_sysval_regid(fs, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);

   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CONFIG, 5);
   OUT_RING(ring, A5XX_HLSQ_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                  A5XX_HLSQ_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) | A5XX_HLSQ_VS_CONFIG_ENABLED);
   OUT_RING(ring, binning ? 0 :
                  (A5XX_HLSQ_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                   A5XX_HLSQ_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) | A5XX_HLSQ_FS_CONFIG_ENABLED));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONFIG, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CNTL, 5);
   OUT_RING(ring, A5XX_HLSQ_VS_CNTL_INSTRLEN(vs_instrlen));
   OUT_RING(ring, binning ? 0 :
                  (A5XX_HLSQ_FS_CNTL_INSTRLEN(fs_instrlen) |
                   COND(gfx->fs.v->has_ssbo, A5XX_HLSQ_FS_CNTL_SSBO_ENABLE)));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_VS_CONFIG, 5);
   OUT_RING(ring, A5XX_SP_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                  A5XX_SP_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) | A5XX_SP_VS_CONFIG_ENABLED);
   OUT_RING(ring, binning ? 0 :
                  (A5XX_SP_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                   A5XX_SP_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) | A5XX_SP_FS_CONFIG_ENABLED));
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_SP_CS_CONFIG, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_VS_CONSTLEN, 2);
   OUT_RING(ring, vs_constlen);
   OUT_RING(ring, vs_instrlen);
   OUT_PKT4(ring, REG_A5XX_HLSQ_FS_CONSTLEN, 2);
   OUT_RING(ring, binning ? 0 : fs_constlen);
   OUT_RING(ring, binning ? 0 : fs_instrlen);
   OUT_PKT4(ring, REG_A5XX_HLSQ_HS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_DS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_GS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_HLSQ_CS_CONSTLEN, 2);
   OUT_RING(ring, 0);
   OUT_RING(ring, 0);

   OUT_PKT4(ring, REG_A5XX_SP_VS_CTRL_REG0, 1);
   OUT_RING(ring, A5XX_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(vs->info.max_half_reg + 1) |
                  A5XX_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(vs->info.max_reg + 1) |
                  COND(vs_instrlen != 0, A5XX_SP_VS_CTRL_REG0_BUFFER) | 0x2 |
                  A5XX_SP_VS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(vs)) |
                  COND(vs->need_pixlod, A5XX_SP_VS_CTRL_REG0_PIXLODENABLE));

   struct ir3_shader_linkage l = {0};
   ir3_link_shaders(&l, vs, fs, true);
   OUT_PKT4(ring, REG_A5XX_VPC_VAR_DISABLE(0), 4);
   for (unsigned i = 0; i < 4; i++)
      OUT_RING(ring, ~l.varmask[i]);
   uint8_t pos_loc = l.max_loc, psize_loc = ~0;
   if (VALIDREG(pos_regid))
      ir3_link_add(&l, VARYING_SLOT_POS, pos_regid, 0xf, l.max_loc);
   if (VALIDREG(psize_regid)) {
      psize_loc = l.max_loc;
      ir3_link_add(&l, VARYING_SLOT_PSIZ, psize_regid, 0x1, l.max_loc);
   }
   for (unsigned i = 0, j = 0; i < 16 && j < l.cnt; i++) {
      uint32_t reg = A5XX_SP_VS_OUT_REG_A_REGID(l.var[j].regid) |
                     A5XX_SP_VS_OUT_REG_A_COMPMASK(l.var[j].compmask);
      j++;
      reg |= A5XX_SP_VS_OUT_REG_B_REGID(l.var[j].regid) |
             A5XX_SP_VS_OUT_REG_B_COMPMASK(l.var[j].compmask);
      j++;
      OUT_PKT4(ring, REG_A5XX_SP_VS_OUT_REG(i), 1);
      OUT_RING(ring, reg);
   }
   for (unsigned i = 0, j = 0; i < 8 && j < l.cnt; i++) {
      uint32_t reg = A5XX_SP_VS_VPC_DST_REG_OUTLOC0(l.var[j].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC1(l.var[j + 1].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC2(l.var[j + 2].loc) |
                     A5XX_SP_VS_VPC_DST_REG_OUTLOC3(l.var[j + 3].loc);
      j += 4;
      OUT_PKT4(ring, REG_A5XX_SP_VS_VPC_DST_REG(i), 1);
      OUT_RING(ring, reg);
   }
   rd_gfx_shader_obj(ring, vshader, REG_A5XX_SP_VS_OBJ_START);
   if (vs_instrlen)
      rd_gfx_load_shader(ring, vshader, SB4_VS_SHADER, vs_instrlen);

   OUT_PKT4(ring, REG_A5XX_PC_PRIM_VTX_CNTL, 1);
   OUT_RING(ring, COND(vs->writes_psize, A5XX_PC_PRIM_VTX_CNTL_PSIZE));
   OUT_PKT4(ring, REG_A5XX_SP_PRIMITIVE_CNTL, 1);
   OUT_RING(ring, A5XX_SP_PRIMITIVE_CNTL_VSOUT(l.cnt));
   OUT_PKT4(ring, REG_A5XX_VPC_CNTL_0, 1);
   OUT_RING(ring, A5XX_VPC_CNTL_0_STRIDE_IN_VPC(l.max_loc) |
                  COND(fs->total_in > 0, A5XX_VPC_CNTL_0_VARYING) | 0x10000);

   if (binning) {
      OUT_PKT4(ring, REG_A5XX_SP_FS_OBJ_START, 6);
      for (unsigned i = 0; i < 6; i++)
         OUT_RING(ring, 0);
   } else {
      rd_gfx_shader_obj(ring, &gfx->fs, REG_A5XX_SP_FS_OBJ_START);
   }
   OUT_PKT4(ring, REG_A5XX_HLSQ_CONTROL_0_REG, 5);
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(fssz) |
                  A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(TWO_QUADS) | 0x00000880));
   OUT_RING(ring, binning ? 0 : A5XX_HLSQ_CONTROL_1_REG_PRIMALLOCTHRESHOLD(63));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_2_REG_FACEREGID(face_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_SAMPLEID(samp_id_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_SAMPLEMASK(samp_mask_regid) |
                  A5XX_HLSQ_CONTROL_2_REG_CENTERRHW(ij_regid[IJ_PERSP_CENTER_RHW])));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_PIXEL(ij_regid[IJ_PERSP_PIXEL]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_PIXEL(ij_regid[IJ_LINEAR_PIXEL]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_CENTROID(ij_regid[IJ_PERSP_CENTROID]) |
                  A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_CENTROID(ij_regid[IJ_LINEAR_CENTROID])));
   OUT_RING(ring, binning ? 0 : (A5XX_HLSQ_CONTROL_4_REG_XYCOORDREGID(coord_regid) |
                  A5XX_HLSQ_CONTROL_4_REG_ZWCOORDREGID(zwcoord_regid) |
                  A5XX_HLSQ_CONTROL_4_REG_IJ_PERSP_SAMPLE(ij_regid[IJ_PERSP_SAMPLE]) |
                  A5XX_HLSQ_CONTROL_4_REG_IJ_LINEAR_SAMPLE(ij_regid[IJ_LINEAR_SAMPLE])));
   OUT_PKT4(ring, REG_A5XX_SP_FS_CTRL_REG0, 1);
   OUT_RING(ring, binning ? 0 : (COND(fs->total_in > 0, A5XX_SP_FS_CTRL_REG0_VARYING) | 0x40002 |
                  COND(fs_instrlen != 0, A5XX_SP_FS_CTRL_REG0_BUFFER) |
                  A5XX_SP_FS_CTRL_REG0_THREADSIZE(fssz) |
                  A5XX_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(fs->info.max_half_reg + 1) |
                  A5XX_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(fs->info.max_reg + 1) |
                  A5XX_SP_FS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(fs)) |
                  COND(fs->need_pixlod || fs->need_full_quad, A5XX_SP_FS_CTRL_REG0_PIXLODENABLE)));
   OUT_PKT4(ring, REG_A5XX_HLSQ_UPDATE_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x020fffff);
   OUT_PKT4(ring, REG_A5XX_VPC_GS_SIV_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x0000ffff);
   OUT_PKT4(ring, REG_A5XX_SP_SP_CNTL, 1);
   OUT_RING(ring, binning ? 0 : 0x00000010);

   uint32_t ij_bits = 0, rb_ij_bits = 0;
   static const uint32_t gras_ij[IJ_COUNT] = {
      [IJ_PERSP_PIXEL] = A5XX_GRAS_CNTL_IJ_PERSP_PIXEL,
      [IJ_PERSP_SAMPLE] = A5XX_GRAS_CNTL_IJ_PERSP_SAMPLE,
      [IJ_PERSP_CENTROID] = A5XX_GRAS_CNTL_IJ_PERSP_CENTROID,
      [IJ_PERSP_CENTER_RHW] = A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_PIXEL] = A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_CENTROID] = A5XX_GRAS_CNTL_IJ_LINEAR_CENTROID,
      [IJ_LINEAR_SAMPLE] = A5XX_GRAS_CNTL_IJ_LINEAR_SAMPLE,
   };
   static const uint32_t rb_ij[IJ_COUNT] = {
      [IJ_PERSP_PIXEL] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_PIXEL,
      [IJ_PERSP_SAMPLE] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_SAMPLE,
      [IJ_PERSP_CENTROID] = A5XX_RB_RENDER_CONTROL0_IJ_PERSP_CENTROID,
      [IJ_PERSP_CENTER_RHW] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_PIXEL] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL,
      [IJ_LINEAR_CENTROID] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_CENTROID,
      [IJ_LINEAR_SAMPLE] = A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_SAMPLE,
   };
   for (unsigned i = 0; i < IJ_COUNT; i++) {
      if (VALIDREG(ij_regid[i])) {
         ij_bits |= gras_ij[i];
         rb_ij_bits |= rb_ij[i];
      }
   }
   if (!binning && fs->fragcoord_compmask) {
      ij_bits |= A5XX_GRAS_CNTL_COORD_MASK(fs->fragcoord_compmask) | A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL;
      rb_ij_bits |= A5XX_RB_RENDER_CONTROL0_COORD_MASK(fs->fragcoord_compmask) |
                    A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL;
   }
   if (!binning && fs->frag_face) {
      ij_bits |= A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL;
      rb_ij_bits |= A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL;
   }
   if (binning)
      ij_bits = rb_ij_bits = 0;
   OUT_PKT4(ring, REG_A5XX_GRAS_CNTL, 1);
   OUT_RING(ring, ij_bits);
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_CONTROL0, 2);
   OUT_RING(ring, rb_ij_bits);
   OUT_RING(ring, binning ? 0 : (COND(VALIDREG(samp_mask_regid), A5XX_RB_RENDER_CONTROL1_SAMPLEMASK) |
                  COND(fs->frag_face, A5XX_RB_RENDER_CONTROL1_FACENESS) |
                  COND(VALIDREG(samp_id_regid), A5XX_RB_RENDER_CONTROL1_SAMPLEID) |
                  COND(VALIDREG(ij_regid[IJ_PERSP_CENTER_RHW]), A5XX_RB_RENDER_CONTROL1_CENTERRHW) |
                  COND(fs->sample_shading, A5XX_RB_RENDER_CONTROL1_SAMPLEMODE(3))));
   OUT_PKT4(ring, REG_A5XX_SP_FS_OUTPUT_REG(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, binning ? 0 :
                     (A5XX_SP_FS_OUTPUT_REG_REGID(color_regid[i]) |
                      COND(color_regid[i] & HALF_REG_ID, A5XX_SP_FS_OUTPUT_REG_HALF_PRECISION)));
   OUT_PKT4(ring, REG_A5XX_VPC_PACK, 1);
   OUT_RING(ring, A5XX_VPC_PACK_NUMNONPOSVAR(pos_loc) | A5XX_VPC_PACK_PSIZELOC(psize_loc));

   uint32_t vinterp[8] = {0}, vpsrepl[8] = {0};
   for (int j = -1; (j = ir3_next_varying(fs, j)) < (int)fs->inputs_count;) {
      unsigned compmask = fs->inputs[j].compmask;
      uint32_t loc = fs->inputs[j].inloc;
      if (fs->inputs[j].slot == VARYING_SLOT_PNTC) {
         /* gl_PointCoord: S and T replaced by the point sprite coordinate
          * (upper-left origin, as Vulkan wants: '01' S, '10' T), z = 0, w = 1 */
         if (compmask & 0x1) {
            vpsrepl[loc / 16] |= 0x1 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x2) {
            vpsrepl[loc / 16] |= 0x2 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x4) {
            vinterp[loc / 16] |= 0x2 << ((loc % 16) * 2);
            loc++;
         }
         if (compmask & 0x8)
            vinterp[loc / 16] |= 0x3 << ((loc % 16) * 2);
         continue;
      }
      if (fs->inputs[j].flat) {
         for (unsigned i = 0; i < 4; i++) {
            if (compmask & (1 << i)) {
               vinterp[loc / 16] |= 1 << ((loc % 16) * 2);
               loc++;
            }
         }
      }
   }
   if (binning) {
      memset(vinterp, 0, sizeof(vinterp));
      memset(vpsrepl, 0, sizeof(vpsrepl));
   }
   OUT_PKT4(ring, REG_A5XX_VPC_VARYING_INTERP_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, vinterp[i]);
   OUT_PKT4(ring, REG_A5XX_VPC_VARYING_PS_REPL_MODE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT_RING(ring, vpsrepl[i]);
   OUT_PKT4(ring, REG_A5XX_GRAS_VS_CL_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_VPC_CLIP_CNTL, 1);
   OUT_RING(ring, A5XX_VPC_CLIP_CNTL_CLIP_DIST_03_LOC(0xff) |
                  A5XX_VPC_CLIP_CNTL_CLIP_DIST_47_LOC(0xff));
   OUT_PKT4(ring, REG_A5XX_PC_CLIP_CNTL, 1);
   OUT_RING(ring, 0);
   if (fs_instrlen)
      rd_gfx_load_shader(ring, &gfx->fs, SB4_FS_SHADER, fs_instrlen);
   OUT_PKT4(ring, REG_A5XX_VFD_CONTROL_1, 5);
   OUT_RING(ring, A5XX_VFD_CONTROL_1_REGID4VTX(vertex_regid) |
                  A5XX_VFD_CONTROL_1_REGID4INST(instance_regid) | 0xfc0000);
   OUT_RING(ring, 0x0000fcfc);
   OUT_RING(ring, 0x0000fcfc);
   OUT_RING(ring, 0x000000fc);
   OUT_RING(ring, 0);
   return l.max_loc;
}

void
rd_gfx_const(struct fd_ringbuffer *ring, enum a4xx_state_block sb, uint32_t constid,
             uint32_t sizedwords, const uint32_t *dwords)
{
   uint32_t align_sz = align(sizedwords, 4);
   OUT_PKT7(ring, CP_LOAD_STATE4, 3 + align_sz);
   OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(constid / 4) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                  CP_LOAD_STATE4_0_NUM_UNIT(DIV_ROUND_UP(sizedwords, 4)));
   OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
   OUT_RING(ring, 0);
   for (unsigned i = 0; i < sizedwords; i++)
      OUT_RING(ring, dwords[i]);
   for (unsigned i = sizedwords; i < align_sz; i++)
      OUT_RING(ring, 0);
}

static void
rd_gfx_emit_push(struct fd_ringbuffer *ring, enum a4xx_state_block sb,
                 const struct rd_gfx_shader *shader, unsigned constlen, const uint32_t *push)
{
   unsigned first = shader->push_first;
   unsigned end = MIN2(shader->push_end, constlen);
   if (end > first)
      rd_gfx_const(ring, sb, first, end - first, push + first);
}

static void
rd_gfx_consts(struct fd_ringbuffer *ring, struct rd_device *device,
              const struct rd_gfx_shader *shader, enum a4xx_state_block sb,
              const struct rd_draw *draw, const struct rd_descriptor *descriptors,
               int32_t vertex_base, uint32_t view_index, bool load_view, bool load_static)
{
   const struct ir3_shader_variant *v = shader->v;
   const struct ir3_const_state *state = ir3_const_state(v);
   unsigned constlen = v->constlen * 4;
   /* push constants */
   rd_gfx_emit_push(ring, sb, shader, constlen, draw->push);
   if (load_view && RD_GFX_VIEW_DWORD < constlen) {
      const uint32_t view[4] = { view_index };
      rd_gfx_const(ring, sb, RD_GFX_VIEW_DWORD, 4, view);
   }
   /* buffer addresses, two dwords each */
   const struct rd_pipeline *res = shader->res;
   if (res->buffer_count && RD_GFX_BUFFER_SIZE_DWORD < constlen) {
      uint32_t sizes[RD_GFX_MAX_BUFFERS] = {0};
      for (unsigned i = 0; i < res->buffer_count; i++) {
         const struct rd_descriptor *descriptor = &descriptors[res->buffer_descriptors[i]];
         sizes[i] = descriptor->buffer ? descriptor->range : 0;
      }
      rd_gfx_const(ring, sb, RD_GFX_BUFFER_SIZE_DWORD, res->buffer_count, sizes);
   }
   if (res->buffer_count && RD_GFX_PUSH_DWORDS < constlen) {
      unsigned count = res->buffer_count;
      unsigned dwords = align(2 * count, 4);
      OUT_PKT7(ring, CP_LOAD_STATE4, 3 + dwords);
      OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(RD_GFX_PUSH_DWORDS / 4) |
                     CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) | CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                     CP_LOAD_STATE4_0_NUM_UNIT(dwords / 4));
      OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
      OUT_RING(ring, 0);
      for (unsigned i = 0; i < count; i++) {
         const struct rd_descriptor *d = &descriptors[res->buffer_descriptors[i]];
         if (d->buffer && d->buffer->memory)
            OUT_RELOC(ring, d->buffer->memory->bo, d->buffer->offset + d->offset, 0, 0);
         else
            OUT_RELOC(ring, device->control, 0, 0, 0);
      }
      for (unsigned i = 2 * count; i < dwords; i++)
         OUT_RING(ring, 0);
   }
   /* constant data (e.g. dynamically indexed constant arrays) */
   if (load_static && v->constant_data_size) {
      if (ir3_const_can_upload(&state->allocs, IR3_CONST_ALLOC_UBO_PTRS, v->constlen)) {
         unsigned base = state->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4;
         unsigned count = align(state->num_ubos, 2);
         OUT_PKT7(ring, CP_LOAD_STATE4, 3 + 2 * count);
         OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                        CP_LOAD_STATE4_0_STATE_BLOCK(sb) | CP_LOAD_STATE4_0_NUM_UNIT(count / 2));
         OUT_RING(ring, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
         OUT_RING(ring, 0);
         for (unsigned i = 0; i < count; i++) {
            if (i == (unsigned)state->consts_ubo.idx) {
               OUT_RELOC(ring, shader->bo, v->info.constant_data_offset, 0, 0);
            } else {
               OUT_RING(ring, 0);
               OUT_RING(ring, 0);
            }
         }
      }
      for (unsigned i = 0; i < state->ubo_state.num_enabled; i++) {
         const struct ir3_ubo_range *range = &state->ubo_state.range[i];
         if (range->ubo.block != (uint32_t)state->consts_ubo.idx || range->offset >= 16 * v->constlen)
            continue;
         unsigned size = MIN2(range->end - range->start, 16 * v->constlen - range->offset);
         if (size)
            rd_gfx_const(ring, sb, range->offset / 4, size / 4,
                         (const uint32_t *)((const uint8_t *)v->bin +
                                            v->info.constant_data_offset + range->start));
      }
   }
   unsigned base = state->allocs.max_const_offset_vec4 * 4;
   if (load_static && v->imm_state.count && base < constlen)
      rd_gfx_const(ring, sb, base, MIN2(v->imm_state.count, constlen - base),
                   v->imm_state.values);
   if (sb == SB4_VS_SHADER && v->need_driver_params) {
      struct ir3_driver_params_vs params = {
         .vtxid_base = vertex_base,
         .instid_base = draw->first_instance,
         .is_indexed_draw = draw->indexed ? ~0u : 0,
      };
      unsigned dp = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4;
      if (dp < constlen) {
         unsigned size = MIN2(state->num_driver_params, constlen - dp);
         if (size)
            rd_gfx_const(ring, sb, dp, size, (const uint32_t *)&params);
      }
   }
}

static bool
rd_vertex_binding_offset(VkDeviceSize buffer_size, VkDeviceSize binding_offset,
                         uint32_t attribute_offset, VkDeviceSize *offset)
{
   if (binding_offset > buffer_size || attribute_offset > buffer_size - binding_offset)
      return false;
   *offset = binding_offset + attribute_offset;
   return true;
}

static uint32_t
rd_vertex_fetch_size(VkDeviceSize buffer_size, VkDeviceSize binding_offset,
                     uint32_t attribute_offset, VkDeviceSize binding_size)
{
   VkDeviceSize offset;
   if (!rd_vertex_binding_offset(buffer_size, binding_offset, attribute_offset, &offset))
      return 0;
   VkDeviceSize size = buffer_size - offset;
   if (binding_size != VK_WHOLE_SIZE) {
      if (attribute_offset >= binding_size)
         return 0;
      size = MIN2(size, binding_size - attribute_offset);
   }
   return MIN2(size, UINT32_MAX);
}

static void
rd_gfx_vertex_buffers(struct fd_ringbuffer *ring, struct rd_device *device,
                       const struct rd_gfx_pipeline *gfx, const struct rd_draw *draw,
                       const struct ir3_shader_variant *vs)
{
   const struct vk_vertex_input_state *vi = gfx->state.vi;
   unsigned j = 0;
   for (unsigned i = 0; i < vs->inputs_count; i++) {
      if (vs->inputs[i].sysval || !vs->inputs[i].compmask)
         continue;
      unsigned location = vs->inputs[i].slot - VERT_ATTRIB_GENERIC0;
      if (!vi || location >= MESA_VK_MAX_VERTEX_ATTRIBUTES ||
          !(vi->attributes_valid & (1u << location)))
         continue;
      const struct vk_vertex_attribute_state *attr = &vi->attributes[location];
      const struct vk_vertex_binding_state *binding = &vi->bindings[attr->binding];
      enum pipe_format pfmt = vk_format_to_pipe_format(attr->format);
      const struct rd_buffer *buffer = draw->vertex_buffers[attr->binding];
      VkDeviceSize offset = 0;
      uint32_t size = 0;
      OUT_PKT4(ring, REG_A5XX_VFD_FETCH(j), 4);
      if (buffer && buffer->memory &&
          rd_vertex_binding_offset(buffer->vk.size, draw->vertex_offsets[attr->binding],
                                   attr->offset, &offset) && offset < buffer->vk.size) {
          size = rd_vertex_fetch_size(buffer->vk.size, draw->vertex_offsets[attr->binding],
                                      attr->offset, draw->vertex_sizes[attr->binding]);
         OUT_RELOC(ring, buffer->memory->bo, buffer->offset + offset, 0, 0);
      } else {
         OUT_RELOC(ring, device->control, 0, 0, 0);
      }
      OUT_RING(ring, size);
      OUT_RING(ring, binding->stride);

      OUT_PKT4(ring, REG_A5XX_VFD_DECODE(j), 2);
      OUT_RING(ring, A5XX_VFD_DECODE_INSTR_IDX(j) | A5XX_VFD_DECODE_INSTR_FORMAT(rd5_pipe2vtx(pfmt)) |
                     COND(binding->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE,
                          A5XX_VFD_DECODE_INSTR_INSTANCED) |
                     A5XX_VFD_DECODE_INSTR_SWAP(rd5_pipe2swap(pfmt)) | A5XX_VFD_DECODE_INSTR_UNK30 |
                     COND(!util_format_is_pure_integer(pfmt), A5XX_VFD_DECODE_INSTR_FLOAT));
      OUT_RING(ring, MAX2(1, binding->divisor));
      OUT_PKT4(ring, REG_A5XX_VFD_DEST_CNTL(j), 1);
      OUT_RING(ring, A5XX_VFD_DEST_CNTL_INSTR_WRITEMASK(vs->inputs[i].compmask) |
                     A5XX_VFD_DEST_CNTL_INSTR_REGID(vs->inputs[i].regid));
      j++;
   }
   OUT_PKT4(ring, REG_A5XX_VFD_CONTROL_0, 1);
   OUT_RING(ring, A5XX_VFD_CONTROL_0_VTXCNT(j));
}

static enum adreno_rb_blend_factor
rd_blend_factor(VkBlendFactor f)
{
   switch (f) {
   case VK_BLEND_FACTOR_ZERO: return FACTOR_ZERO;
   case VK_BLEND_FACTOR_ONE: return FACTOR_ONE;
   case VK_BLEND_FACTOR_SRC_COLOR: return FACTOR_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return FACTOR_ONE_MINUS_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR: return FACTOR_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return FACTOR_ONE_MINUS_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA: return FACTOR_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return FACTOR_ONE_MINUS_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA: return FACTOR_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return FACTOR_ONE_MINUS_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR: return FACTOR_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return FACTOR_ONE_MINUS_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return FACTOR_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return FACTOR_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR: return FACTOR_SRC1_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return FACTOR_ONE_MINUS_SRC1_COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA: return FACTOR_SRC1_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return FACTOR_ONE_MINUS_SRC1_ALPHA;
   default: return FACTOR_ZERO;
   }
}

static enum a3xx_rb_blend_opcode
rd_blend_op(VkBlendOp op)
{
   switch (op) {
   case VK_BLEND_OP_ADD: return BLEND_DST_PLUS_SRC;
   case VK_BLEND_OP_SUBTRACT: return BLEND_SRC_MINUS_DST;
   case VK_BLEND_OP_REVERSE_SUBTRACT: return BLEND_DST_MINUS_SRC;
   case VK_BLEND_OP_MIN: return BLEND_MIN_DST_SRC;
   case VK_BLEND_OP_MAX: return BLEND_MAX_DST_SRC;
   default: return BLEND_DST_PLUS_SRC;
   }
}

static enum pc_di_primtype
rd_primtype(VkPrimitiveTopology topology)
{
   switch (topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return DI_PT_POINTLIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return DI_PT_LINELIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return DI_PT_LINESTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return DI_PT_TRILIST;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return DI_PT_TRISTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return DI_PT_TRIFAN;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return DI_PT_LINE_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return DI_PT_LINESTRIP_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return DI_PT_TRI_ADJ;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return DI_PT_TRISTRIP_ADJ;
   default: return DI_PT_TRILIST;
   }
}

static bool
rd_gfx_resources_unchanged(const struct rd_gfx_program_cache *cache,
                           const struct rd_gfx_pipeline *gfx,
                           const struct rd_draw *draw, uint32_t gmem_input_slot)
{
   /* GMEM input attachments are tile-specific state, not just descriptors. */
   return cache && gmem_input_slot == UINT32_MAX &&
      cache->resource_pipeline == gfx &&
      cache->vs_descriptors == draw->descriptors[0] &&
      cache->fs_descriptors == draw->descriptors[1];
}

void
rd_gfx_viewport(struct fd_ringbuffer *ring, const VkViewport *vp)
{
   OUT_WFI5(ring);
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_VPORT_XOFFSET_0, 6);
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_XOFFSET_0(vp->x + vp->width * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_XSCALE_0(vp->width * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_YOFFSET_0(vp->y + vp->height * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_YSCALE_0(vp->height * 0.5f));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_ZOFFSET_0(vp->minDepth));
   OUT_RING(ring, A5XX_GRAS_CL_VPORT_ZSCALE_0(vp->maxDepth - vp->minDepth));
}

static uint32_t
rd_gfx_draw_initiator(const struct rd_draw *draw)
{
   return CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(rd_primtype(draw->pipeline->gfx->dynamic.ia.primitive_topology)) |
          CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY);
}

void
rd_gfx_draw_auto(struct fd_ringbuffer *ring, const struct rd_draw *draw, bool use_visibility)
{
   OUT_PKT7(ring, CP_DRAW_INDX_OFFSET, 3);
   OUT_RING(ring, rd_gfx_draw_initiator(draw) |
                  (use_visibility ? CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) : 0) |
                  CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX) |
                  CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_32_BIT));
   OUT_RING(ring, draw->instance_count);
   OUT_RING(ring, draw->vertex_count);
}

bool
rd_native_draw_supported(const struct rd_draw *draw)
{
   const struct rd_buffer *args = draw->indirect;
   VkDeviceSize size = draw->indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
   if (!debug_get_option_native_draw_indirect() || !args || draw->indirect_count ||
       !args->memory || !args->memory->bo ||
       (draw->indirect_offset & 3) || draw->indirect_offset > args->vk.size ||
       size > args->vk.size - draw->indirect_offset || args->offset > UINT32_MAX ||
       draw->indirect_offset > UINT32_MAX - args->offset ||
       size > UINT32_MAX - args->offset - draw->indirect_offset)
      return false;
   if (draw->indexed && (!draw->index_buffer || !draw->index_buffer->memory ||
       !draw->index_buffer->memory->bo || draw->index_offset > draw->index_buffer->vk.size ||
       (draw->index_type != VK_INDEX_TYPE_UINT16 && draw->index_type != VK_INDEX_TYPE_UINT32)))
      return false;
   const struct ir3_shader_variant *v = draw->pipeline->gfx->vs.v;
   if (v->need_driver_params) {
      const struct ir3_const_state *state = ir3_const_state(v);
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
      /* Dwords, not bytes: A5xx's IR3 upload unit is four vec4s. */
      unsigned size = align(state->num_driver_params, 16);
      if (!size || size > sizeof(struct ir3_driver_params_vs) / 4 || (base & 3) ||
          base > v->constlen || size > (v->constlen - base) * 4)
         return false;
   }
   return true;
}

/* Indexed records have firstIndex between the vertex and instance bases.
 * Keep the two record layouts explicit so neither shader nor VFD setup can
 * accidentally consume firstIndex as a vertex base. */
static void
rd_indirect_draw_base_offsets(bool indexed, uint32_t offsets[2])
{
   offsets[0] = indexed ? offsetof(VkDrawIndexedIndirectCommand, vertexOffset) :
                          offsetof(VkDrawIndirectCommand, firstVertex);
   offsets[1] = indexed ? offsetof(VkDrawIndexedIndirectCommand, firstInstance) :
                          offsetof(VkDrawIndirectCommand, firstInstance);
}

static VkResult
rd_gfx_indirect_params(struct rd_device *device, struct fd_ringbuffer *ring,
                        const struct rd_draw *draw)
{
   const struct ir3_shader_variant *v = draw->pipeline->gfx->vs.v;
   VkDeviceSize src = draw->indirect->offset + draw->indirect_offset;
   uint32_t offsets[2];
   rd_indirect_draw_base_offsets(draw->indexed, offsets);
   if (v->need_driver_params) {
      const struct ir3_const_state *state = ir3_const_state(v);
      unsigned count = align(state->num_driver_params, 16);
      struct fd_bo *bo = fd_bo_new(device->fd, sizeof(struct ir3_driver_params_vs), FD_BO_NOMAP,
                                   "radish-indirect-vs-params");
      if (!bo)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      struct ir3_driver_params_vs params = {.is_indexed_draw = draw->indexed ? ~0u : 0};
      const uint32_t *words = (const uint32_t *)&params;
      OUT_PKT7(ring, CP_MEM_WRITE, 2 + sizeof(params) / 4);
      OUT_RELOC(ring, bo, 0, 0, 0);
      for (unsigned i = 0; i < sizeof(params) / 4; i++)
         OUT_RING(ring, words[i]);
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      for (unsigned i = 0; i < 2; i++) {
         OUT_PKT7(ring, CP_MEM_TO_MEM, 5);
         OUT_RING(ring, 0);
         OUT_RELOC(ring, bo, offsetof(struct ir3_driver_params_vs, vtxid_base) + i * 4, 0, 0);
         OUT_RELOC(ring, draw->indirect->memory->bo, src + offsets[i], 0, 0);
      }
      OUT_PKT7(ring, CP_WAIT_MEM_WRITES, 0);
      OUT_WFI5(ring);
      unsigned base = state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
      /* count is dwords; A5xx native uploads use four-vec4 units. */
      OUT_PKT7(ring, CP_LOAD_STATE4, 3);
      OUT_RING(ring, CP_LOAD_STATE4_0_DST_OFF(base) | CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                     CP_LOAD_STATE4_0_STATE_BLOCK(SB4_VS_SHADER) | CP_LOAD_STATE4_0_NUM_UNIT(count / 4));
      OUT_RELOC(ring, bo, 0, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS), 0);
      fd_bo_del(bo);
   }
   OUT_WFI5(ring);
   for (unsigned i = 0; i < 2; i++) {
      OUT_PKT7(ring, CP_MEM_TO_REG, 3);
      OUT_RING(ring, CP_MEM_TO_REG_0_REG(REG_A5XX_VFD_INDEX_OFFSET + i) |
                     CP_MEM_TO_REG_0_CNT(1) | CP_MEM_TO_REG_0_WAIT_CACHE_FLUSH);
      OUT_RELOC(ring, draw->indirect->memory->bo, src + offsets[i], 0, 0);
   }
   return VK_SUCCESS;
}

static void
rd_gfx_draw_indirect(struct fd_ringbuffer *ring, const struct rd_draw *draw)
{
   uint32_t initiator = rd_gfx_draw_initiator(draw);
   if (draw->indexed) {
      unsigned size = draw->index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
      const struct rd_buffer *ib = draw->index_buffer;
      OUT_PKT7(ring, CP_DRAW_INDX_INDIRECT, 6);
      OUT_RING(ring, initiator | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                     CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(size == 2 ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT));
      OUT_RELOC(ring, ib->memory->bo, ib->offset + draw->index_offset, 0, 0);
      OUT_RING(ring, MIN2((ib->vk.size - draw->index_offset) / size, UINT32_MAX));
   } else {
      OUT_PKT7(ring, CP_DRAW_INDIRECT, 3);
      OUT_RING(ring, initiator | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX));
   }
   OUT_RELOC(ring, draw->indirect->memory->bo,
      draw->indirect->offset + draw->indirect_offset, 0, 0);
}

bool
rd_gfx_draw(struct fd_ringbuffer *ring, struct rd_device *device,
            const struct rd_render *render, const struct rd_draw *draw,
            struct rd_gfx_program_cache *program_cache, bool emit_viewport,
            uint32_t gmem_input_slot, bool binning)
{
   const struct rd_gfx_pipeline *gfx = draw->pipeline->gfx;
   if (!rd_stage_resources_ready(gfx->vs.res,
                                 binning ? gfx->vs_binning.v : gfx->vs.v,
                                 draw->descriptors[0]) ||
       (!binning && !rd_stage_resources_ready(gfx->fs.res, gfx->fs.v, draw->descriptors[1]))) {
      /* Do not submit a draw with stale texture state. Valid resources pass
       * the same construction used by the emitter; no hardware guess here. */
      vk_device_set_lost(&device->vk, "Radish graphics resource preflight failed");
      return false;
   }
   const struct vk_dynamic_graphics_state *dyn = &gfx->dynamic;
   unsigned nr = 0;
   uint32_t components = 0;
   for (unsigned i = 0; i < render->color_count; i++) {
      if (render->color[i].view) {
         components |= 0xf << (4 * i);
         nr = i + 1;
      }
   }
   if (draw->rasterizer_discard)
      nr = 0;
   if (binning)
      nr = components = 0;
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_COMPONENTS, 1);
   OUT_RING(ring, components);
   /* depth and stencil (VkCompareOp and VkStencilOp map 1:1) */
   const struct vk_depth_stencil_state *ds = &draw->ds;
   bool has_depth = render->depth.view && vk_format_has_depth(render->depth.view->vk.format);
   const struct rd_image_view *sview = render->stencil.view;
   bool has_stencil = sview && vk_format_has_stencil(sview->vk.format);
   uint32_t depth_cntl = 0, stencil_cntl = 0, refmask = 0, refmask_bf = 0;
   if (has_depth && ds->depth.test_enable)
      depth_cntl |= A5XX_RB_DEPTH_CNTL_ZFUNC((enum adreno_compare_func)ds->depth.compare_op) |
                    A5XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A5XX_RB_DEPTH_CNTL_Z_READ_ENABLE |
                    COND(ds->depth.write_enable && !draw->rasterizer_discard, A5XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE);
   if (has_stencil && ds->stencil.test_enable) {
      const struct vk_stencil_test_face_state *f = &ds->stencil.front, *b = &ds->stencil.back;
      stencil_cntl = A5XX_RB_STENCIL_CONTROL_STENCIL_READ | A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE |
                     A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF |
                     A5XX_RB_STENCIL_CONTROL_FUNC((enum adreno_compare_func)f->op.compare) | A5XX_RB_STENCIL_CONTROL_FAIL((enum adreno_stencil_op)f->op.fail) |
                     A5XX_RB_STENCIL_CONTROL_ZPASS((enum adreno_stencil_op)f->op.pass) | A5XX_RB_STENCIL_CONTROL_ZFAIL((enum adreno_stencil_op)f->op.depth_fail) |
                     A5XX_RB_STENCIL_CONTROL_FUNC_BF((enum adreno_compare_func)b->op.compare) | A5XX_RB_STENCIL_CONTROL_FAIL_BF((enum adreno_stencil_op)b->op.fail) |
                     A5XX_RB_STENCIL_CONTROL_ZPASS_BF((enum adreno_stencil_op)b->op.pass) |
                     A5XX_RB_STENCIL_CONTROL_ZFAIL_BF((enum adreno_stencil_op)b->op.depth_fail);
      refmask = A5XX_RB_STENCILREFMASK_STENCILREF(f->reference) |
                A5XX_RB_STENCILREFMASK_STENCILMASK(f->compare_mask) |
                A5XX_RB_STENCILREFMASK_STENCILWRITEMASK(draw->rasterizer_discard ? 0 : f->write_mask);
      refmask_bf = A5XX_RB_STENCILREFMASK_BF_STENCILREF(b->reference) |
                   A5XX_RB_STENCILREFMASK_BF_STENCILMASK(b->compare_mask) |
                   A5XX_RB_STENCILREFMASK_BF_STENCILWRITEMASK(draw->rasterizer_discard ? 0 : b->write_mask);
   }
   bool fragz = !binning && (gfx->fs.v->no_earlyz || gfx->fs.v->has_kill || gfx->fs.v->writes_pos);
   OUT_PKT4(ring, REG_A5XX_RB_ALPHA_CONTROL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_STENCIL_CONTROL, 1);
   OUT_RING(ring, stencil_cntl);
   OUT_PKT4(ring, REG_A5XX_RB_STENCILREFMASK, 2);
   OUT_RING(ring, refmask);
   OUT_RING(ring, refmask_bf);
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_CNTL, 1);
   OUT_RING(ring, depth_cntl);
   OUT_PKT4(ring, REG_A5XX_GRAS_LRZ_CNTL, 1);
   OUT_RING(ring, 0);
   OUT_PKT4(ring, REG_A5XX_RB_DEPTH_PLANE_CNTL, 1);
   OUT_RING(ring, COND(fragz, A5XX_RB_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                  COND(fragz && gfx->fs.v->fragcoord_compmask, A5XX_RB_DEPTH_PLANE_CNTL_UNK1));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_DEPTH_PLANE_CNTL, 1);
   OUT_RING(ring, COND(!binning && fragz, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                  COND(fragz && gfx->fs.v->fragcoord_compmask, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_UNK1));

   /* Scissor: the dynamic or static scissor clipped to the render area. */
   int32_t minx = MAX2(draw->scissor.offset.x, render->area.offset.x);
   int32_t miny = MAX2(draw->scissor.offset.y, render->area.offset.y);
   int32_t maxx = MIN2((int64_t)draw->scissor.offset.x + draw->scissor.extent.width,
                       (int64_t)render->area.offset.x + render->area.extent.width) - 1;
   int32_t maxy = MIN2((int64_t)draw->scissor.offset.y + draw->scissor.extent.height,
                       (int64_t)render->area.offset.y + render->area.extent.height) - 1;
   if (maxx < minx || maxy < miny) {
      /* Empty scissor: nothing to draw. */
      return false;
   }
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0, 2);
   OUT_RING(ring, A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(miny));
   OUT_RING(ring, A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(maxx) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(maxy));
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0, 2);
   OUT_RING(ring, A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(miny));
   OUT_RING(ring, A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(maxx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(maxy));

   if (emit_viewport)
      rd_gfx_viewport(ring, &draw->viewport);

   unsigned max_loc;
   /* Program switches change constant-bank layout. Reuse only immutable
    * shader data within this render's consecutive same-program draws. */
   bool load_static = !debug_get_option_gfx_const_reuse() || !program_cache ||
                      program_cache->pipeline != gfx;
   if (program_cache && program_cache->pipeline == gfx) {
      max_loc = program_cache->max_loc;
   } else {
      max_loc = rd_gfx_program(ring, gfx, binning);
      if (program_cache) {
         program_cache->pipeline = gfx;
         program_cache->max_loc = max_loc;
      }
   }

   uint32_t su_cntl = A5XX_GRAS_SU_CNTL_LINEHALFWIDTH(draw->line_width / 2.0f) |
                      COND(draw->bias_enable, A5XX_GRAS_SU_CNTL_POLY_OFFSET) |
                      A5XX_GRAS_SU_CNTL_LINE_MODE(render->samples > 1 ? RECTANGULAR : BRESENHAM);
   if (draw->cull & VK_CULL_MODE_FRONT_BIT)
      su_cntl |= A5XX_GRAS_SU_CNTL_CULL_FRONT;
   if (draw->cull & VK_CULL_MODE_BACK_BIT)
      su_cntl |= A5XX_GRAS_SU_CNTL_CULL_BACK;
   if (draw->front == VK_FRONT_FACE_CLOCKWISE)
      su_cntl |= A5XX_GRAS_SU_CNTL_FRONT_CW;
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_CNTL, 1);
   OUT_RING(ring, su_cntl);
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POINT_MINMAX, 2);
   OUT_RING(ring, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
   OUT_RING(ring, A5XX_GRAS_SU_POINT_SIZE(1.0f));
   OUT_PKT4(ring, REG_A5XX_GRAS_SU_POLY_OFFSET_SCALE, 3);
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_SCALE(draw->bias_enable ? draw->bias_slope : 0));
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_OFFSET(draw->bias_enable ? draw->bias_constant : 0));
   OUT_RING(ring, A5XX_GRAS_SU_POLY_OFFSET_OFFSET_CLAMP(draw->bias_enable ? draw->bias_clamp : 0));
   OUT_PKT4(ring, REG_A5XX_PC_RASTER_CNTL, 1);
   OUT_RING(ring, rd_polygon_raster_cntl(draw->polygon_mode));
   OUT_PKT4(ring, REG_A5XX_GRAS_CL_CNTL, 1);
   OUT_RING(ring, A5XX_GRAS_CL_CNTL_ZERO_GB_SCALE_Z);
   /* Vulkan's provoking vertex is the first one (PC_PRIMITIVE_CNTL below). */

   uint32_t posz_regid = binning ? regid(63, 0) : ir3_find_output_regid(gfx->fs.v, FRAG_RESULT_DEPTH);
   uint32_t smask_regid = binning ? regid(63, 0) : ir3_find_output_regid(gfx->fs.v, FRAG_RESULT_SAMPLE_MASK);
   OUT_PKT4(ring, REG_A5XX_RB_FS_OUTPUT_CNTL, 1);
   OUT_RING(ring, A5XX_RB_FS_OUTPUT_CNTL_MRT(nr) |
                  COND(!binning && gfx->fs.v->writes_pos, A5XX_RB_FS_OUTPUT_CNTL_FRAG_WRITES_Z) |
                  COND(VALIDREG(smask_regid), A5XX_RB_FS_OUTPUT_CNTL_FRAG_WRITES_SAMPMASK));
   OUT_PKT4(ring, REG_A5XX_SP_FS_OUTPUT_CNTL, 1);
   OUT_RING(ring, A5XX_SP_FS_OUTPUT_CNTL_MRT(nr) |
                  A5XX_SP_FS_OUTPUT_CNTL_DEPTH_REGID(binning ? regid(63, 0) : posz_regid) |
                  A5XX_SP_FS_OUTPUT_CNTL_SAMPLEMASK_REGID(binning ? regid(63, 0) : smask_regid));

   int32_t vertex_base = draw->indexed ? draw->vertex_offset : (int32_t)draw->first_vertex;
   rd_gfx_consts(ring, device, &gfx->vs, SB4_VS_SHADER,
                  draw, draw->descriptors[0], vertex_base, render->view_index, true, load_static);
   if (!binning)
      rd_gfx_consts(ring, device, &gfx->fs, SB4_FS_SHADER, draw, draw->descriptors[1], 0,
                    render->view_index, gmem_input_slot == UINT32_MAX, load_static);

   /* blending */
   uint32_t mrt_blend = 0;
   if (!binning) {
   for (unsigned i = 0; i < A5XX_MAX_RENDER_TARGETS; i++) {
      const struct vk_color_blend_attachment_state *a =
         i < draw->cb.attachment_count ? &draw->cb.attachments[i] : NULL;
      uint32_t mask = (a && !draw->rasterizer_discard) ? a->write_mask : 0;
      uint32_t control = A5XX_RB_MRT_CONTROL_ROP_CODE(ROP_COPY) |
                         A5XX_RB_MRT_CONTROL_COMPONENT_ENABLE(mask);
      uint32_t blend = 0;
      bool is_int = false, has_alpha = true;
      if (i < render->color_count && render->color[i].view) {
         enum pipe_format pf = vk_format_to_pipe_format(render->color[i].view->vk.format);
         is_int = util_format_is_pure_integer(pf);
         has_alpha = util_format_has_alpha(pf);
      }
      if (a && a->blend_enable && !is_int) {
         blend = A5XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(rd_blend_factor(a->src_color_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(rd_blend_op(a->color_blend_op)) |
                 A5XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(rd_blend_factor(a->dst_color_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(rd_blend_factor(a->src_alpha_blend_factor)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(rd_blend_op(a->alpha_blend_op)) |
                 A5XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(rd_blend_factor(a->dst_alpha_blend_factor));
         control |= A5XX_RB_MRT_CONTROL_BLEND | COND(has_alpha, A5XX_RB_MRT_CONTROL_BLEND2);
         mrt_blend |= 1u << i;
      }
      OUT_PKT4(ring, REG_A5XX_RB_MRT_CONTROL(i), 1);
      OUT_RING(ring, control);
      OUT_PKT4(ring, REG_A5XX_RB_MRT_BLEND_CONTROL(i), 1);
      OUT_RING(ring, blend);
   }
   OUT_PKT4(ring, REG_A5XX_SP_BLEND_CNTL, 1);
   OUT_RING(ring, A5XX_SP_BLEND_CNTL_ENABLE_BLEND(mrt_blend) | A5XX_SP_BLEND_CNTL_UNK8 |
                  COND(draw->alpha_to_coverage, A5XX_SP_BLEND_CNTL_ALPHA_TO_COVERAGE));
   OUT_PKT4(ring, REG_A5XX_RB_BLEND_CNTL, 1);
   OUT_RING(ring, A5XX_RB_BLEND_CNTL_ENABLE_BLEND(mrt_blend) | A5XX_RB_BLEND_CNTL_INDEPENDENT_BLEND |
                  COND(draw->alpha_to_coverage, A5XX_RB_BLEND_CNTL_ALPHA_TO_COVERAGE) |
                  A5XX_RB_BLEND_CNTL_SAMPLE_MASK(draw->sample_mask));
   const float *bc = draw->cb.blend_constants;
   OUT_PKT4(ring, REG_A5XX_RB_BLEND_RED, 8);
   for (unsigned c = 0; c < 4; c++) {
      OUT_RING(ring, A5XX_RB_BLEND_RED_FLOAT(bc[c]) |
                     A5XX_RB_BLEND_RED_UINT(CLAMP(bc[c], 0.f, 1.f) * 0xff) |
                     A5XX_RB_BLEND_RED_SINT(CLAMP(bc[c], -1.f, 1.f) * 0x7f));
      OUT_RING(ring, A5XX_RB_BLEND_RED_F32(bc[c]));
   }
   }

   const struct rd_pipeline *vres = gfx->vs.res, *fres = gfx->fs.res;
   bool resources_unchanged = !binning && rd_gfx_resources_unchanged(program_cache, gfx, draw,
                                                                      gmem_input_slot);
   if (!resources_unchanged) {
      if (program_cache && !binning)
         program_cache->resources_changed = true;
      rd_emit_stage_textures(device, ring, SB4_VS_TEX, vres,
                             binning ? gfx->vs_binning.v : gfx->vs.v,
                             draw->descriptors[0], UINT32_MAX);
      rd_emit_stage_image_constants(ring, vres,
                                    binning ? gfx->vs_binning.v : gfx->vs.v,
                                    draw->descriptors[0], SB4_VS_SHADER);
      if (!binning)
         rd_emit_stage_textures(device, ring, SB4_FS_TEX, fres, gfx->fs.v,
                                draw->descriptors[1], gmem_input_slot);
      if (!binning && (fres->buffer_count || fres->resource_usage.image_count))
         rd_emit_stage_ibos(device, ring, fres, gfx->fs.v, draw->descriptors[1]);
   }
   if (program_cache && gmem_input_slot == UINT32_MAX) {
      program_cache->resource_pipeline = gfx;
      program_cache->vs_descriptors = draw->descriptors[0];
      program_cache->fs_descriptors = draw->descriptors[1];
   } else if (program_cache) {
      program_cache->resource_pipeline = NULL;
      program_cache->vs_descriptors = NULL;
      program_cache->fs_descriptors = NULL;
   }
   OUT_PKT4(ring, REG_A5XX_TPL1_VS_TEX_COUNT, 1);
   OUT_RING(ring, MAX2(MAX2(vres->resource_usage.texture_count, vres->resource_usage.sampler_count),
                      (binning ? gfx->vs_binning.v : gfx->vs.v)->image_mapping.tex_base +
                      (binning ? gfx->vs_binning.v : gfx->vs.v)->image_mapping.num_tex));
   OUT_PKT4(ring, REG_A5XX_TPL1_FS_TEX_COUNT, 1);
   /* a5xx.xml defines TEX_COUNT as a whole reg32 uint, not a 4-bit field:
    * the 20 slots including input attachments are representable here. */
   OUT_RING(ring, binning ? 0 : MAX2(fres->resource_usage.texture_count, fres->resource_usage.sampler_count));
   OUT_PKT4(ring, REG_A5XX_TPL1_CS_TEX_COUNT, 1);
   OUT_RING(ring, 0);

   rd_gfx_vertex_buffers(ring, device, gfx, draw,
                         binning ? gfx->vs_binning.v : gfx->vs.v);
   OUT_PKT4(ring, REG_A5XX_VFD_INDEX_OFFSET, 2);
   OUT_RING(ring, vertex_base);
   OUT_RING(ring, draw->first_instance);
   if (draw->indexed && draw->index_type != VK_INDEX_TYPE_UINT16 &&
       draw->index_type != VK_INDEX_TYPE_UINT32)
      return false;
   uint32_t index_size = draw->index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
   bool restart = dyn->ia.primitive_restart_enable && draw->indexed;
   OUT_PKT4(ring, REG_A5XX_PC_RESTART_INDEX, 1);
   OUT_RING(ring, restart ? (index_size == 2 ? 0xffff : 0xffffffff) : 0xffffffff);
   OUT_PKT4(ring, REG_A5XX_PC_PRIMITIVE_CNTL, 1);
   OUT_RING(ring, A5XX_PC_PRIMITIVE_CNTL_STRIDE_IN_VPC(max_loc) |
                  COND(restart, A5XX_PC_PRIMITIVE_CNTL_PRIMITIVE_RESTART));
   /* No SAMPLES_PASSED bits: the sample counter counts without them in
    * bypass mode, and with them set a draw stopped rasterizing after its
    * first 12 vertices (probe: tests/gfx/triangle vbo, TRI_QUADS+TRI_STATS). */
   OUT_PKT4(ring, REG_A5XX_RB_RENDER_CNTL, 1);
   OUT_RING(ring, 0x8 | COND(binning, A5XX_RB_RENDER_CNTL_BINNING_PASS |
                                     A5XX_RB_RENDER_CNTL_DISABLE_COLOR_PIPE));
   OUT_PKT4(ring, REG_A5XX_GRAS_SC_CNTL, 1);
   OUT_RING(ring, 0x8 | COND(binning, A5XX_GRAS_SC_CNTL_BINNING_PASS));

   /* In the tiled consumer IB, emit setup only. The caller programs the
    * input attachment and coordinates after switching shaders, then draws. */
   if (gmem_input_slot != UINT32_MAX) {
      assert(!draw->indexed);
      return true;
   }
   if (draw->indirect) {
      if (rd_gfx_indirect_params(device, ring, draw) != VK_SUCCESS) {
         vk_device_set_lost(&device->vk, "Radish indirect parameter allocation failed");
         return false;
      }
      rd_gfx_draw_indirect(ring, draw);
      return true;
   }
   if (draw->indexed) {
      const struct rd_buffer *ib = draw->index_buffer;
      VkDeviceSize first_offset = (VkDeviceSize)draw->first_index * index_size;
      if (!ib || !ib->memory || first_offset > ib->vk.size - MIN2(draw->index_offset, ib->vk.size) ||
          draw->index_offset > ib->vk.size)
         return false;
      VkDeviceSize offset = draw->index_offset + first_offset;
      VkDeviceSize available = ib->vk.size - offset;
      uint32_t max_indices = available / index_size;
      if (draw->vertex_count > max_indices)
         return false;
      OUT_PKT7(ring, CP_DRAW_INDX_OFFSET, 7);
       OUT_RING(ring, rd_gfx_draw_initiator(draw) |
                      (program_cache && program_cache->use_visibility ?
                         CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) : 0) |
                      CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                     CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(index_size == 2 ? INDEX4_SIZE_16_BIT :
                                                                        INDEX4_SIZE_32_BIT));
      OUT_RING(ring, draw->instance_count);
      OUT_RING(ring, draw->vertex_count);
      OUT_RING(ring, 0);
      OUT_RELOC(ring, ib->memory->bo, ib->offset + offset, 0, 0);
      OUT_RING(ring, max_indices);
   } else {
      rd_gfx_draw_auto(ring, draw, program_cache && program_cache->use_visibility);
   }
   return true;
}

/* Indirect parameters are read on the CPU: commands run in order and each
 * submission completes before the next, so earlier writes are visible. */
VkResult
rd_resolve_draw_indirect(struct rd_device *device, struct rd_draw *draw)
{
   const struct rd_buffer *buffer = draw->indirect;
   if (draw->indirect_count) {
      const struct rd_buffer *counts = draw->indirect_count;
      if (!counts->memory || !counts->memory->bo ||
          draw->indirect_count_offset > counts->vk.size ||
          sizeof(uint32_t) > counts->vk.size - draw->indirect_count_offset)
         return VK_ERROR_UNKNOWN;
      if (fd_bo_cpu_prep(counts->memory->bo, device->pipe, FD_BO_PREP_READ))
         return VK_ERROR_DEVICE_LOST;
      const uint8_t *count_map = fd_bo_map(counts->memory->bo);
      if (!count_map)
         return VK_ERROR_MEMORY_MAP_FAILED;
      count_map += counts->offset + draw->indirect_count_offset;
      if (counts->memory->cached)
         util_flush_inval_range((void *)count_map, sizeof(uint32_t));
      __sync_synchronize();
      uint32_t draw_count;
      memcpy(&draw_count, count_map, sizeof(draw_count));
      if (!rd_indirect_count_includes_draw(draw->indirect_draw_index, draw_count)) {
         draw->vertex_count = 0;
         draw->instance_count = 0;
         draw->indirect = NULL;
         return VK_SUCCESS;
      }
   }
   VkDeviceSize size = draw->indexed ? sizeof(VkDrawIndexedIndirectCommand) :
                                       sizeof(VkDrawIndirectCommand);
   if (!buffer || !buffer->memory || draw->indirect_offset > buffer->vk.size ||
       size > buffer->vk.size - draw->indirect_offset)
      return VK_ERROR_UNKNOWN;
   if (fd_bo_cpu_prep(buffer->memory->bo, device->pipe, FD_BO_PREP_READ))
      return VK_ERROR_DEVICE_LOST;
   const uint8_t *map = fd_bo_map(buffer->memory->bo);
   if (!map)
      return VK_ERROR_MEMORY_MAP_FAILED;
   map += buffer->offset + draw->indirect_offset;
   if (buffer->memory->cached)
      util_flush_inval_range((void *)map, size);
   __sync_synchronize();
   if (draw->indexed) {
      VkDrawIndexedIndirectCommand c;
      memcpy(&c, map, sizeof(c));
      draw->vertex_count = c.indexCount;
      draw->instance_count = c.instanceCount;
      draw->first_index = c.firstIndex;
      draw->vertex_offset = c.vertexOffset;
      draw->first_instance = c.firstInstance;
   } else {
      VkDrawIndirectCommand c;
      memcpy(&c, map, sizeof(c));
      draw->vertex_count = c.vertexCount;
      draw->instance_count = c.instanceCount;
      draw->first_vertex = c.firstVertex;
      draw->first_instance = c.firstInstance;
   }
   draw->indirect = NULL;
   return VK_SUCCESS;
}

