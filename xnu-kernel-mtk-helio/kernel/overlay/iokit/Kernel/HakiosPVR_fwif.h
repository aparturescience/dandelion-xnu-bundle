/*
 * Exact PowerVR Rogue GE8320 (BVNC 22.87.104.18) Firmware Interface (FWIF) &
 * Imagination DRM UAPI structs with compile-time size & offset verification.
 *
 * Matches Linux drivers/gpu/drm/imagination/pvr_rogue_fwif*.h and include/uapi/drm/pvr_drm.h.
 */
#ifndef _HAKIOS_PVR_FWIF_H_
#define _HAKIOS_PVR_FWIF_H_

#include <stddef.h>
#include <stdint.h>

#define PVR_ALIGNED(n) __attribute__((aligned(n)))
#define PVR_OFF_CHK(t, m, o) static_assert(offsetof(t, m) == (o), "offset mismatch: " #t "." #m)
#define PVR_SZ_CHK(t, s)     static_assert(sizeof(t) == (s), "size mismatch: " #t)

/* ---- Firmware constants ---- */

#define PVR_FWIF_DM_GP          0u
#define PVR_FWIF_DM_GEOM        2u
#define PVR_FWIF_DM_FRAG        3u
#define PVR_FWIF_DM_CDM         4u

#define PVR_CCB_TYPE_TASK       (1u << 15)
#define PVR_CCB_CMD_GEOM        (201u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK)
#define PVR_CCB_CMD_TQ_3D       (202u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK)
#define PVR_CCB_CMD_FRAG        (203u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK)
#define PVR_CCB_CMD_FRAG_PR     (204u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK)
#define PVR_CCB_CMD_CDM         (205u | PVR_CMD_MAGIC_SHIFTED | PVR_CCB_TYPE_TASK)
#define PVR_CCB_CMD_FENCE       (212u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCB_CMD_UPDATE      (213u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCB_CMD_FENCE_PR    (215u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_CCB_CMD_PADDING     (221u | PVR_CMD_MAGIC_SHIFTED)

#define PVR_CLEANUP_FWCOMMONCONTEXT 0u
#define PVR_CLEANUP_HWRTDATA        1u
#define PVR_CLEANUP_FREELIST        2u

#define PVR_PM_PAGE_SIZE            4096u
#define PVR_PM_PAGE_SHIFT           12u
#define PVR_FREELIST_ALIGN_BYTES    16u
#define PVR_FREELIST_ALIGN_MASK     3u /* 4 entries = 16 bytes */
#define PVR_MAX_FREELISTS_SIZE      3u

/* ---- FWIF shared primitives ---- */

struct rogue_fwif_dllist_node {
	uint32_t p;
	uint32_t n;
};

struct rogue_fwif_dma_addr {
	uint64_t dev_addr PVR_ALIGNED(8);
	uint32_t fw_addr;
	uint32_t padding;
} PVR_ALIGNED(8);

struct rogue_fwif_ufo {
	uint32_t addr;
	uint32_t value;
};

struct rogue_fwif_cleanup_ctl {
	uint32_t submitted_commands;
	uint32_t executed_commands;
} PVR_ALIGNED(8);

struct rogue_fwif_cccb_ctl {
	uint32_t write_offset;
	uint32_t read_offset;
	uint32_t dep_offset;
	uint32_t wrap_mask;
	uint32_t read_offset2;
	uint32_t read_offset3;
	uint32_t read_offset4;
	uint32_t padding;
} PVR_ALIGNED(8);
PVR_SZ_CHK(struct rogue_fwif_cccb_ctl, 32);

struct rogue_fwif_workest_kick_data {
	uint16_t return_data_index PVR_ALIGNED(8);
	uint32_t cycles_prediction PVR_ALIGNED(8);
	uint64_t deadline PVR_ALIGNED(8);
};

struct rogue_fwif_ccb_cmd_header {
	uint32_t cmd_type;
	uint32_t cmd_size;
	uint32_t ext_job_ref;
	uint32_t int_job_ref;
	struct rogue_fwif_workest_kick_data work_est_kick_data PVR_ALIGNED(8);
};
PVR_OFF_CHK(struct rogue_fwif_ccb_cmd_header, work_est_kick_data, 16);
PVR_SZ_CHK(struct rogue_fwif_ccb_cmd_header, 40);

/* ---- FreeList & HWRT FWIF ---- */

struct rogue_fwif_rta_ctl {
	uint32_t render_target_index;
	uint32_t current_render_target;
	uint32_t active_render_targets;
	uint32_t cumul_active_render_targets;
	uint32_t valid_render_targets_fw_addr;
	uint32_t rta_num_partial_renders_fw_addr;
	uint32_t max_rts;
	uint32_t rta_ctl_flags;
} PVR_ALIGNED(8);
PVR_SZ_CHK(struct rogue_fwif_rta_ctl, 32);

struct rogue_fwif_freelist {
	uint64_t freelist_dev_addr PVR_ALIGNED(8);
	uint64_t current_dev_addr PVR_ALIGNED(8);
	uint32_t current_stack_top;
	uint32_t max_pages;
	uint32_t grow_pages;
	uint32_t current_pages;
	uint32_t allocated_page_count;
	uint32_t allocated_mmu_page_count;
	uint32_t freelist_id;
	uint32_t grow_pending;
	uint32_t ready_pages;
	uint32_t freelist_flags;
	uint32_t pm_global_pb;
	uint32_t padding;
} PVR_ALIGNED(8);
PVR_OFF_CHK(struct rogue_fwif_freelist, ready_pages, 48);
PVR_SZ_CHK(struct rogue_fwif_freelist, 64);

struct rogue_fwif_hwrtdata_common {
	uint32_t geom_caches_need_zeroing;
	uint32_t screen_pixel_max;
	uint64_t multi_sample_ctl PVR_ALIGNED(8);
	uint64_t flipped_multi_sample_ctl;
	uint32_t tpc_stride;
	uint32_t tpc_size;
	uint32_t te_screen;
	uint32_t mtile_stride;
	uint32_t teaa;
	uint32_t te_mtile1;
	uint32_t te_mtile2;
	uint32_t isp_merge_lower_x;
	uint32_t isp_merge_lower_y;
	uint32_t isp_merge_upper_x;
	uint32_t isp_merge_upper_y;
	uint32_t isp_merge_scale_x;
	uint32_t isp_merge_scale_y;
	uint32_t rgn_header_size;
	uint32_t isp_mtile_size;
	uint32_t padding;
} PVR_ALIGNED(8);
PVR_OFF_CHK(struct rogue_fwif_hwrtdata_common, isp_mtile_size, 80);
PVR_SZ_CHK(struct rogue_fwif_hwrtdata_common, 88);

struct rogue_fwif_hwrtdata {
	uint64_t pm_mlist_dev_addr PVR_ALIGNED(8);
	uint64_t vce_cat_base[4] PVR_ALIGNED(8);
	uint64_t vce_last_cat_base[4] PVR_ALIGNED(8);
	uint64_t te_cat_base[4] PVR_ALIGNED(8);
	uint64_t te_last_cat_base[4] PVR_ALIGNED(8);
	uint64_t alist_cat_base PVR_ALIGNED(8);
	uint64_t alist_last_cat_base PVR_ALIGNED(8);
	uint64_t pm_alist_stack_pointer PVR_ALIGNED(8);
	uint32_t pm_mlist_stack_pointer;
	uint32_t hwrt_data_common_fw_addr;
	uint32_t hwrt_data_flags;
	uint32_t state;
	uint32_t freelists_fw_addr[PVR_MAX_FREELISTS_SIZE] PVR_ALIGNED(8);
	uint32_t freelist_hwr_snapshot[PVR_MAX_FREELISTS_SIZE];
	uint64_t vheap_table_dev_addr PVR_ALIGNED(8);
	struct rogue_fwif_rta_ctl rta_ctl;
	uint64_t tail_ptrs_dev_addr PVR_ALIGNED(8);
	uint64_t macrotile_array_dev_addr PVR_ALIGNED(8);
	uint64_t rgn_header_dev_addr PVR_ALIGNED(8);
	uint64_t rtc_dev_addr PVR_ALIGNED(8);
	uint32_t owner_geom_not_used_by_host PVR_ALIGNED(8);
	uint32_t geom_caches_need_zeroing;
	struct rogue_fwif_cleanup_ctl cleanup_state PVR_ALIGNED(64);
} PVR_ALIGNED(64);
PVR_OFF_CHK(struct rogue_fwif_hwrtdata, freelists_fw_addr, 176);
PVR_OFF_CHK(struct rogue_fwif_hwrtdata, rta_ctl, 208);
PVR_OFF_CHK(struct rogue_fwif_hwrtdata, cleanup_state, 320);
PVR_SZ_CHK(struct rogue_fwif_hwrtdata, 384);

/* ---- Context & Ctx-State FWIF ---- */

struct rogue_fwif_geom_ctx_state_per_geom {
	uint64_t geom_reg_vdm_call_stack_pointer PVR_ALIGNED(8);
	uint64_t geom_reg_vdm_call_stack_pointer_init PVR_ALIGNED(8);
	uint32_t geom_reg_vbs_so_prim[4];
	uint16_t geom_current_idx;
	uint16_t padding[3];
} PVR_ALIGNED(8);
PVR_SZ_CHK(struct rogue_fwif_geom_ctx_state_per_geom, 40);

struct rogue_fwif_geom_ctx_state {
	struct rogue_fwif_geom_ctx_state_per_geom geom_core[4];
} PVR_ALIGNED(8);
PVR_SZ_CHK(struct rogue_fwif_geom_ctx_state, 160);

struct rogue_fwif_frag_ctx_state {
	uint32_t frag_reg_pm_deallocated_mask_status;
	uint32_t frag_reg_dm_pds_mtilefree_status;
	uint32_t ctx_state_flags;
	uint32_t frag_reg_isp_store[4]; /* GE8320 has 1 raster pipe; 4 slots covers all XE configs */
} PVR_ALIGNED(8);

struct rogue_fwif_compute_ctx_state {
	uint32_t ctx_state_flags;
};

struct rogue_fwif_geom_registers_caswitch {
	uint64_t geom_reg_vdm_context_state_base_addr;
	uint64_t geom_reg_vdm_context_state_resume_addr;
	uint64_t geom_reg_ta_context_state_base_addr;
	struct {
		uint64_t geom_reg_vdm_context_store_task0;
		uint64_t geom_reg_vdm_context_store_task1;
		uint64_t geom_reg_vdm_context_store_task2;
		uint64_t geom_reg_vdm_context_resume_task0;
		uint64_t geom_reg_vdm_context_resume_task1;
		uint64_t geom_reg_vdm_context_resume_task2;
		uint64_t geom_reg_vdm_context_store_task3;
		uint64_t geom_reg_vdm_context_store_task4;
		uint64_t geom_reg_vdm_context_resume_task3;
		uint64_t geom_reg_vdm_context_resume_task4;
	} geom_state[2];
};

struct rogue_fwif_static_rendercontext_state {
	struct rogue_fwif_geom_registers_caswitch ctxswitch_regs[2] PVR_ALIGNED(8);
};

struct rogue_fwif_cdm_registers_cswitch {
	uint64_t cdmreg_cdm_context_pds0;
	uint64_t cdmreg_cdm_context_pds1;
	uint64_t cdmreg_cdm_terminate_pds;
	uint64_t cdmreg_cdm_terminate_pds1;
	uint64_t cdmreg_cdm_resume_pds0;
	uint64_t cdmreg_cdm_context_pds0_b;
	uint64_t cdmreg_cdm_resume_pds0_b;
};

struct rogue_fwif_static_computecontext_state {
	struct rogue_fwif_cdm_registers_cswitch ctxswitch_regs PVR_ALIGNED(8);
};

struct rogue_fwif_fwcommoncontext {
	uint32_t ccbctl_fw_addr;
	uint32_t ccb_fw_addr;
	struct rogue_fwif_dma_addr ccb_meta_dma_addr;
	uint32_t context_state_addr PVR_ALIGNED(8);
	uint32_t fw_com_ctx_flags;
	uint32_t priority;
	uint32_t priority_seq_num;
	uint32_t rf_cmd_addr PVR_ALIGNED(8);
	uint32_t stats_pending;
	int32_t  stats_num_stores;
	int32_t  stats_num_out_of_memory;
	int32_t  stats_num_partial_renders;
	uint32_t dm;
	uint64_t wait_signal_address PVR_ALIGNED(8);
	struct rogue_fwif_dllist_node wait_signal_node PVR_ALIGNED(8);
	struct rogue_fwif_dllist_node buf_stalled_node PVR_ALIGNED(8);
	uint64_t cbuf_queue_ctrl_addr PVR_ALIGNED(8);
	uint64_t robustness_address PVR_ALIGNED(8);
	uint32_t max_deadline_ms;
	uint8_t  read_offset_needs_reset;
	uint8_t  _pad109[3];
	struct rogue_fwif_dllist_node waiting_node PVR_ALIGNED(8);
	struct rogue_fwif_dllist_node run_node PVR_ALIGNED(8);
	struct rogue_fwif_ufo last_failed_ufo;
	uint32_t fw_mem_context_fw_addr;
	uint32_t server_common_context_id;
	uint32_t pid;
	uint32_t geom_oom_disabled;
} PVR_ALIGNED(8);
PVR_OFF_CHK(struct rogue_fwif_fwcommoncontext, context_state_addr, 24);
PVR_OFF_CHK(struct rogue_fwif_fwcommoncontext, dm, 60);
PVR_OFF_CHK(struct rogue_fwif_fwcommoncontext, fw_mem_context_fw_addr, 136);
PVR_OFF_CHK(struct rogue_fwif_fwcommoncontext, geom_oom_disabled, 148);
PVR_SZ_CHK(struct rogue_fwif_fwcommoncontext, 152);

struct rogue_fwif_fwrendercontext {
	struct rogue_fwif_fwcommoncontext geom_context;
	struct rogue_fwif_fwcommoncontext frag_context;
	struct rogue_fwif_static_rendercontext_state static_render_context_state;
	uint32_t work_est_ccb_submitted;
	uint32_t fw_render_ctx_flags;
} PVR_ALIGNED(8);

struct rogue_fwif_fwcomputecontext {
	struct rogue_fwif_fwcommoncontext cdm_context;
	struct rogue_fwif_static_computecontext_state static_compute_context_state;
	uint32_t work_est_ccb_submitted;
	uint32_t compute_ctx_flags;
	uint32_t wgp_state;
	uint32_t wgp_checksum;
	uint32_t core_mask_a;
	uint32_t core_mask_b;
} PVR_ALIGNED(8);

struct rogue_fwif_fwtransfercontext {
	struct rogue_fwif_fwcommoncontext tq_context;
} PVR_ALIGNED(8);

/* ---- DM Command FWIF structs (GEOM, FRAG, COMPUTE, TRANSFER) ---- */

struct rogue_fwif_cmd_common {
	uint32_t frame_num;
};

struct rogue_fwif_cmd_geom_frag_shared {
	struct rogue_fwif_cmd_common cmn;
	uint32_t hwrt_data_fw_addr;
	uint32_t pr_buffer_fw_addr[2];
};

struct rogue_fwif_geom_regs {
	uint64_t vdm_ctrl_stream_base;
	uint64_t tpu_border_colour_table;
	uint64_t vdm_draw_indirect0;
	uint32_t vdm_draw_indirect1;
	uint32_t ppp_ctrl;
	uint32_t te_psg;
	uint32_t tpu;
	uint32_t vdm_context_resume_task0_size;
	uint32_t vdm_context_resume_task3_size;
	uint32_t pds_ctrl;
	uint32_t view_idx;
	uint32_t pds_coeff_free_prog;
	uint32_t padding;
};
PVR_SZ_CHK(struct rogue_fwif_geom_regs, 64);

struct rogue_fwif_dummy_rgnhdr_init_geom_regs {
	uint64_t te_psgregion_addr;
};

struct rogue_fwif_cmd_geom {
	struct rogue_fwif_cmd_geom_frag_shared cmd_shared;
	struct rogue_fwif_geom_regs regs PVR_ALIGNED(8);
	uint32_t flags PVR_ALIGNED(8);
	struct rogue_fwif_ufo partial_render_geom_frag_fence;
	struct rogue_fwif_dummy_rgnhdr_init_geom_regs dummy_rgnhdr_init_geom_regs PVR_ALIGNED(8);
	uint32_t brn61484_66333_live_rt;
	uint32_t padding;
};
PVR_OFF_CHK(struct rogue_fwif_cmd_geom, regs, 16);
PVR_OFF_CHK(struct rogue_fwif_cmd_geom, flags, 80);
PVR_OFF_CHK(struct rogue_fwif_cmd_geom, partial_render_geom_frag_fence, 84);
PVR_SZ_CHK(struct rogue_fwif_cmd_geom, 112);

struct rogue_fwif_frag_regs {
	uint32_t usc_pixel_output_ctrl;
	uint32_t usc_clear_register[8];
	uint32_t isp_bgobjdepth;
	uint32_t isp_bgobjvals;
	uint32_t isp_aa;
	uint32_t isp_xtp_pipe_enable;
	uint32_t isp_ctl;
	uint32_t tpu;
	uint32_t event_pixel_pds_info;
	uint32_t pixel_phantom;
	uint32_t view_idx;
	uint32_t event_pixel_pds_data;
	uint32_t brn65101_event_pixel_pds_data;
	uint32_t isp_oclqry_stride;
	uint32_t isp_zls_pixels;
	uint32_t rgx_cr_blackpearl_fix;
	uint64_t isp_scissor_base PVR_ALIGNED(8);
	uint64_t isp_dbias_base;
	uint64_t isp_oclqry_base;
	uint64_t isp_zlsctl;
	uint64_t isp_zload_store_base;
	uint64_t isp_stencil_load_store_base;
	uint64_t fb_cdc_zls;
	uint64_t pbe_word[8][3];
	uint64_t tpu_border_colour_table;
	uint64_t pds_bgnd[3];
	uint64_t pds_bgnd_brn65101[3];
	uint64_t pds_pr_bgnd[3];
	uint64_t isp_dummy_stencil_store_base;
	uint64_t isp_dummy_depth_store_base;
	uint32_t rgnhdr_single_rt_size;
	uint32_t rgnhdr_scratch_offset;
};
PVR_OFF_CHK(struct rogue_fwif_frag_regs, isp_scissor_base, 96);
PVR_OFF_CHK(struct rogue_fwif_frag_regs, pbe_word, 152);
PVR_OFF_CHK(struct rogue_fwif_frag_regs, pds_bgnd, 352);
PVR_SZ_CHK(struct rogue_fwif_frag_regs, 448);

struct rogue_fwif_cmd_frag {
	struct rogue_fwif_cmd_geom_frag_shared cmd_shared PVR_ALIGNED(8);
	struct rogue_fwif_frag_regs regs PVR_ALIGNED(8);
	uint32_t flags;
	uint32_t zls_stride;
	uint32_t sls_stride;
	uint32_t execute_count;
};
PVR_OFF_CHK(struct rogue_fwif_cmd_frag, regs, 16);
PVR_OFF_CHK(struct rogue_fwif_cmd_frag, flags, 464);
PVR_SZ_CHK(struct rogue_fwif_cmd_frag, 480);

struct rogue_fwif_compute_regs {
	uint64_t tpu_border_colour_table;
	uint64_t cdm_cb_queue;
	uint64_t cdm_cb_base;
	uint64_t cdm_cb;
	uint64_t cdm_ctrl_stream_base;
	uint64_t cdm_context_state_base_addr;
	uint32_t tpu;
	uint32_t cdm_resume_pds1;
	uint32_t cdm_item;
	uint32_t compute_cluster;
	uint32_t tpu_tag_cdm_ctrl;
	uint32_t padding;
};
PVR_SZ_CHK(struct rogue_fwif_compute_regs, 72);

struct rogue_fwif_cmd_compute {
	struct rogue_fwif_cmd_common common PVR_ALIGNED(8);
	struct rogue_fwif_compute_regs regs;
	uint32_t flags PVR_ALIGNED(8);
	uint32_t num_temp_regions;
	uint32_t stream_start_offset;
	uint32_t execute_count;
};
PVR_OFF_CHK(struct rogue_fwif_cmd_compute, regs, 8);
PVR_OFF_CHK(struct rogue_fwif_cmd_compute, flags, 80);
PVR_SZ_CHK(struct rogue_fwif_cmd_compute, 96);

struct rogue_fwif_transfer_regs {
	uint32_t isp_bgobjvals;
	uint32_t usc_pixel_output_ctrl;
	uint32_t usc_clear_register0;
	uint32_t usc_clear_register1;
	uint32_t usc_clear_register2;
	uint32_t usc_clear_register3;
	uint32_t isp_mtile_size;
	uint32_t isp_render_origin;
	uint32_t isp_ctl;
	uint32_t isp_xtp_pipe_enable;
	uint32_t isp_aa;
	uint32_t event_pixel_pds_info;
	uint32_t event_pixel_pds_code;
	uint32_t event_pixel_pds_data;
	uint32_t isp_render;
	uint32_t isp_rgn;
	uint32_t frag_screen;
	uint64_t pds_bgnd0_base PVR_ALIGNED(8);
	uint64_t pds_bgnd1_base;
	uint64_t pds_bgnd3_sizeinfo;
	uint64_t isp_mtile_base;
	uint64_t pbe_wordx_mrty[9];
};
PVR_OFF_CHK(struct rogue_fwif_transfer_regs, pds_bgnd0_base, 72);
PVR_SZ_CHK(struct rogue_fwif_transfer_regs, 176);

struct rogue_fwif_cmd_transfer {
	struct rogue_fwif_cmd_common common PVR_ALIGNED(8);
	struct rogue_fwif_transfer_regs regs PVR_ALIGNED(8);
	uint32_t flags;
	uint32_t padding;
};
PVR_OFF_CHK(struct rogue_fwif_cmd_transfer, regs, 8);
PVR_OFF_CHK(struct rogue_fwif_cmd_transfer, flags, 184);
PVR_SZ_CHK(struct rogue_fwif_cmd_transfer, 192);

/* ---- KCCB Kick payload structs ---- */

struct rogue_fwif_kccb_cmd_kick_data {
	uint32_t context_fw_addr;
	uint32_t client_woff_update;
	uint32_t client_wrap_mask_update;
	uint32_t num_cleanup_ctl;
	uint32_t cleanup_ctl_fw_addr[3];
	uint32_t work_est_cmd_header_offset;
};
PVR_SZ_CHK(struct rogue_fwif_kccb_cmd_kick_data, 32);

struct rogue_fwif_kccb_cmd_combined_geom_frag_kick_data {
	struct rogue_fwif_kccb_cmd_kick_data geom_cmd_kick_data;
	struct rogue_fwif_kccb_cmd_kick_data frag_cmd_kick_data;
};
PVR_SZ_CHK(struct rogue_fwif_kccb_cmd_combined_geom_frag_kick_data, 64);

#endif /* _HAKIOS_PVR_FWIF_H_ */
