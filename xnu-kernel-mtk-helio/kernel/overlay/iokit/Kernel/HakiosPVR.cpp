/*
 * HakiosPVR: Full PowerVR Rogue GE8320 (BVNC 22.87.104.18) IOService & IOUserClient for MT6765.
 *
 * Implements all 14 upstream Linux Imagination DRM UAPI IOCTLs (include/uapi/drm/pvr_drm.h,
 * selectors 0x40..0x4d) plus kDrmGemClose (0x09), kHakiosSurface (0x7e), and kHakiosShow (0x7f).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <mach/vm_param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <pexpert/pexpert.h>

#include "MiniIOSurface.h"
#include "../../bsd/dev/mtk_gpu_pvr.h"
#include "HakiosPVR_fwif.h"

extern "C" {
void hakios_keep(const char *format, ...) __printflike(1, 2);
void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
uint32_t gPvrClients, gPvrBuffers, gPvrVmContexts, gPvrSubmits, gPvrSubmitFails, gPvrShown;
}
static int gPvrStats;   /* boot-arg pvr_stats=1: periodic STAT/IO lines and free-list creation log */

/* Selectors matching DRM_COMMAND_BASE (0x40) + pvr_drm.h IOCTL offsets 0x00..0x0d */
enum {
	kDrmGemClose            = 0x09,
	kPvrDevQuery            = 0x40,
	kPvrCreateBO            = 0x41,
	kPvrGetBoMmapOffset     = 0x42,
	kPvrCreateVmContext     = 0x43,
	kPvrDestroyVmContext    = 0x44,
	kPvrVmMap               = 0x45,
	kPvrVmUnmap             = 0x46,
	kPvrCreateContext       = 0x47,
	kPvrDestroyContext      = 0x48,
	kPvrCreateFreeList      = 0x49,
	kPvrDestroyFreeList     = 0x4a,
	kPvrCreateHwrtDataset   = 0x4b,
	kPvrDestroyHwrtDataset  = 0x4c,
	kPvrSubmitJobs          = 0x4d,
	kHakiosWaitIdle         = 0x7d,
	kHakiosSurface          = 0x7e,
	kHakiosShow             = 0x7f,
};

struct hakios_wait_req {
	uint32_t flags;      /* 0 = wait idle/gen, 1 = poll idle/gen, 2 = query done/cur gen */
	uint32_t pad;
	uint64_t target_gen; /* input: 0 = wait all queues idle */
	uint64_t done_gen;   /* output: highest gen guaranteed complete */
	uint64_t cur_gen;    /* output: latest submitted gen */
};

/* ---- Imagination DRM UAPI structs (exact ABI match with include/uapi/drm/pvr_drm.h) ---- */

struct drm_gem_close {
	uint32_t handle, pad;
};

struct hakios_gem_close_ex {
	uint32_t handle;
	uint32_t mode;
	uint32_t evict_cnt;
	uint32_t evict[16];
};

struct hakios_vm_unmap_ex {
	uint32_t vm_context_handle;
	uint32_t _padding_4;
	uint64_t device_addr;
	uint64_t size;
	uint64_t retire_gen;
	uint32_t flags; /* in: bit 0 = has retire_gen; out: bit 1 = skipped wait */
	uint32_t pad;
};

struct drm_pvr_obj_array {
	uint32_t stride;
	uint32_t count;
	uint64_t array;
};

struct drm_pvr_ioctl_dev_query_args {
	uint32_t type;
	uint32_t size;
	uint64_t pointer;
};

struct drm_pvr_dev_query_gpu_info {
	uint64_t gpu_id;
	uint32_t num_phantoms;
	uint32_t _padding_c;
};

struct drm_pvr_dev_query_runtime_info {
	uint64_t free_list_min_pages;
	uint64_t free_list_max_pages;
	uint32_t common_store_alloc_region_size;
	uint32_t common_store_partition_space_size;
	uint32_t max_coeffs;
	uint32_t cdm_max_local_mem_size_regs;
};

struct drm_pvr_dev_query_quirks {
	uint64_t quirks;
	uint16_t count;
	uint16_t musthave_count;
	uint32_t _padding_c;
};

struct drm_pvr_dev_query_enhancements {
	uint64_t enhancements;
	uint16_t count;
	uint16_t _padding_a;
	uint32_t _padding_c;
};

struct drm_pvr_heap {
	uint64_t base;
	uint64_t size;
	uint32_t flags;
	uint32_t page_size_log2;
};

struct drm_pvr_dev_query_heap_info {
	struct drm_pvr_obj_array heaps;
};

struct drm_pvr_static_data_area {
	uint16_t area_usage;
	uint16_t location_heap_id;
	uint32_t size;
	uint64_t offset;
};

struct drm_pvr_dev_query_static_data_areas {
	struct drm_pvr_obj_array static_data_areas;
};

#define DRM_PVR_BO_BYPASS_DEVICE_CACHE        (1ULL << 0)
#define DRM_PVR_BO_PM_FW_PROTECT              (1ULL << 1)
#define DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS (1ULL << 2)
#define DRM_PVR_BO_FLAGS_MASK                 0x7ULL

struct drm_pvr_ioctl_create_bo_args {
	uint64_t size;
	uint32_t handle;
	uint32_t _padding_c;
	uint64_t flags;
};

struct drm_pvr_ioctl_get_bo_mmap_offset_args {
	uint32_t handle;
	uint32_t _padding_4;
	uint64_t offset;
};

struct drm_pvr_ioctl_create_vm_context_args {
	uint32_t handle;
	uint32_t _padding_4;
};

struct drm_pvr_ioctl_destroy_vm_context_args {
	uint32_t handle;
	uint32_t _padding_4;
};

struct drm_pvr_ioctl_vm_map_args {
	uint32_t vm_context_handle;
	uint32_t flags;
	uint64_t device_addr;
	uint32_t handle;
	uint32_t _padding_14;
	uint64_t offset;
	uint64_t size;
};

struct drm_pvr_ioctl_vm_unmap_args {
	uint32_t vm_context_handle;
	uint32_t _padding_4;
	uint64_t device_addr;
	uint64_t size;
};

enum {
	DRM_PVR_CTX_TYPE_RENDER        = 0,
	DRM_PVR_CTX_TYPE_COMPUTE       = 1,
	DRM_PVR_CTX_TYPE_TRANSFER_FRAG = 2,
};

struct drm_pvr_ioctl_create_context_args {
	uint32_t type;
	uint32_t flags;
	int32_t  priority;
	uint32_t handle;
	uint64_t static_context_state;
	uint32_t static_context_state_len;
	uint32_t vm_context_handle;
	uint64_t callstack_addr;
};

struct drm_pvr_ioctl_destroy_context_args {
	uint32_t handle;
	uint32_t _padding_4;
};

struct drm_pvr_ioctl_create_free_list_args {
	uint64_t free_list_gpu_addr;
	uint32_t initial_num_pages;
	uint32_t max_num_pages;
	uint32_t grow_num_pages;
	uint32_t grow_threshold;
	uint32_t vm_context_handle;
	uint32_t handle;
};

struct drm_pvr_ioctl_destroy_free_list_args {
	uint32_t handle;
	uint32_t _padding_4;
};

struct drm_pvr_create_hwrt_geom_data_args {
	uint64_t tpc_dev_addr;
	uint32_t tpc_size;
	uint32_t tpc_stride;
	uint64_t vheap_table_dev_addr;
	uint64_t rtc_dev_addr;
};

struct drm_pvr_create_hwrt_rt_data_args {
	uint64_t pm_mlist_dev_addr;
	uint64_t macrotile_array_dev_addr;
	uint64_t region_header_dev_addr;
};

struct drm_pvr_ioctl_create_hwrt_dataset_args {
	struct drm_pvr_create_hwrt_geom_data_args geom_data_args;
	struct drm_pvr_create_hwrt_rt_data_args   rt_data_args[2];
	uint32_t free_list_handles[2];
	uint32_t width;
	uint32_t height;
	uint32_t samples;
	uint32_t layers;
	uint32_t isp_merge_lower_x;
	uint32_t isp_merge_lower_y;
	uint32_t isp_merge_scale_x;
	uint32_t isp_merge_scale_y;
	uint32_t isp_merge_upper_x;
	uint32_t isp_merge_upper_y;
	uint32_t region_header_size;
	uint32_t handle;
};

struct drm_pvr_ioctl_destroy_hwrt_dataset_args {
	uint32_t handle;
	uint32_t _padding_4;
};

enum {
	DRM_PVR_JOB_TYPE_GEOMETRY      = 0,
	DRM_PVR_JOB_TYPE_FRAGMENT      = 1,
	DRM_PVR_JOB_TYPE_COMPUTE       = 2,
	DRM_PVR_JOB_TYPE_TRANSFER_FRAG = 3,
};

struct drm_pvr_hwrt_data_ref {
	uint32_t set_handle;
	uint32_t data_index;
};

struct drm_pvr_job {
	uint32_t type;
	uint32_t context_handle;
	uint32_t flags;
	uint32_t cmd_stream_len;
	uint64_t cmd_stream;
	struct drm_pvr_obj_array sync_ops;
	struct drm_pvr_hwrt_data_ref hwrt;
};

struct drm_pvr_ioctl_submit_jobs_args {
	struct drm_pvr_obj_array jobs;
};

struct hakios_pvr_surface {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset, rowBytes;
	uint32_t width, height, pixelFormat, planes;
};
#define kHakiosDescribe 0xffffffffu

struct hakios_pvr_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

/* ---- GE8320 (22.87.104.18) static tables ---- */

static const struct drm_pvr_heap kGe8320Heaps[6] = {
	{ 0x8000000000ULL, 128ULL << 30, 0, 14 }, /* GENERAL */
	{ 0xDA00000000ULL,   4ULL << 30, 0, 14 }, /* PDS_CODE_DATA */
	{ 0xE000000000ULL,   4ULL << 30, 0, 14 }, /* USC_CODE */
	{ 0xDBF0000000ULL,         0ULL, 0, 14 }, /* RGNHDR (no BRN63142) */
	{ 0xF200000000ULL,   2ULL << 20, 0, 14 }, /* VIS_TEST */
	{ 0xE400000000ULL,  16ULL << 30, 0, 14 }, /* TRANSFER_FRAG */
};

static const struct drm_pvr_static_data_area kGe8320StaticAreas[5] = {
	{ 1, 0,  128,   0 }, /* FENCE in GENERAL */
	{ 3, 0, 1024, 128 }, /* YUV_CSC in GENERAL */
	{ 2, 1,  128,   0 }, /* VDM_SYNC in PDS_CODE_DATA */
	{ 0, 1,  128, 128 }, /* EOT in PDS_CODE_DATA */
	{ 2, 2,  128,   0 }, /* VDM_SYNC in USC_CODE */
};

/* ---- GE8320 command stream parser (exact match with pvr_stream.c + pvr_stream_defs.c) ---- */

struct pvr_stream_field {
	uint16_t offset;
	uint16_t size;   /* 4, 8, or array byte size */
	uint16_t align;  /* 4 or 8 */
};

static const struct pvr_stream_field kGeomStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.vdm_ctrl_stream_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.tpu_border_colour_table), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.ppp_ctrl), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.te_psg), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.vdm_context_resume_task0_size), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.view_idx), 4, 4 },
};

static const struct pvr_stream_field kFragStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_scissor_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_dbias_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_oclqry_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_zlsctl), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_zload_store_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_stencil_load_store_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.pbe_word), 8 * 3 * 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.tpu_border_colour_table), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.pds_bgnd), 3 * 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.pds_pr_bgnd), 3 * 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.usc_clear_register), 8 * 4, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.usc_pixel_output_ctrl), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_bgobjdepth), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_bgobjvals), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_aa), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.isp_ctl), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.event_pixel_pds_info), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.view_idx), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.event_pixel_pds_data), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, zls_stride), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_frag, sls_stride), 4, 4 },
};

static const struct pvr_stream_field kComputeStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_compute, regs.tpu_border_colour_table), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_compute, regs.cdm_ctrl_stream_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_compute, regs.cdm_context_state_base_addr), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_compute, regs.cdm_resume_pds1), 4, 4 },
};

static const struct pvr_stream_field kTransferStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.pds_bgnd0_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.pds_bgnd1_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.pds_bgnd3_sizeinfo), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_mtile_base), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.pbe_wordx_mrty), 9 * 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_bgobjvals), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.usc_pixel_output_ctrl), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.usc_clear_register0), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.usc_clear_register1), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.usc_clear_register2), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.usc_clear_register3), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_mtile_size), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_render_origin), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_ctl), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_aa), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.event_pixel_pds_info), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.event_pixel_pds_code), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.event_pixel_pds_data), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_render), 4, 4 },
	{ (uint16_t)offsetof(struct rogue_fwif_cmd_transfer, regs.isp_rgn), 4, 4 },
};

static const struct pvr_stream_field kStaticRenderStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_reg_vdm_context_state_base_addr), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_reg_vdm_context_state_resume_addr), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_reg_ta_context_state_base_addr), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_store_task0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_store_task1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_store_task2), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_store_task3), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_store_task4), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_resume_task0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_resume_task1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_resume_task2), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_resume_task3), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[0].geom_reg_vdm_context_resume_task4), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_store_task0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_store_task1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_store_task2), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_store_task3), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_store_task4), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_resume_task0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_resume_task1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_resume_task2), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_resume_task3), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_geom_registers_caswitch, geom_state[1].geom_reg_vdm_context_resume_task4), 8, 8 },
};

static const struct pvr_stream_field kStaticComputeStream[] = {
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_context_pds0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_context_pds1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_terminate_pds), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_terminate_pds1), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_resume_pds0), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_context_pds0_b), 8, 8 },
	{ (uint16_t)offsetof(struct rogue_fwif_cdm_registers_cswitch, cdmreg_cdm_resume_pds0_b), 8, 8 },
};

static bool
pvr_stream_parse(const uint8_t *stream, uint32_t stream_len,
    const struct pvr_stream_field *fields, uint32_t nfields,
    uint32_t brn49927_mask, uint16_t brn49927_off,
    uint8_t *dest, uint32_t dest_size)
{
	if (stream == NULL || stream_len < 8u) {
		return false;
	}
	uint32_t main_len = 0, pad = 0;
	memcpy(&main_len, stream, 4);
	memcpy(&pad, stream + 4, 4);
	if (main_len < 8u || main_len > stream_len || pad != 0) {
		return false;
	}
	uint32_t off = 8u;
	for (uint32_t i = 0; i < nfields; i++) {
		off = (off + fields[i].align - 1u) & ~(uint32_t)(fields[i].align - 1u);
		if (off + fields[i].size > main_len || fields[i].offset + fields[i].size > dest_size) {
			return false;
		}
		memcpy(dest + fields[i].offset, stream + off, fields[i].size);
		off += fields[i].size;
	}
	/* Optional extension stream (GE8320 has BRN 49927 -> u32 tpu) */
	if (main_len < stream_len && brn49927_mask != 0) {
		uint32_t eoff = (main_len + 3u) & ~3u;
		while (eoff + 4u <= stream_len) {
			uint32_t hdr = 0;
			memcpy(&hdr, stream + eoff, 4);
			eoff += 4u;
			if ((hdr & brn49927_mask) != 0) {
				if (eoff + 4u > stream_len || brn49927_off + 4u > dest_size) {
					return false;
				}
				memcpy(dest + brn49927_off, stream + eoff, 4);
				eoff += 4u;
			}
			if ((hdr & (1u << 28)) == 0) {
				break;
			}
		}
	}
	return true;
}

/* ---- Per-client resource structures ---- */

#define PVR_MAX_BUFFERS    8192u
#define PVR_MAX_VM_CTXS    64u
#define PVR_MAX_VM_MAPS    8192u
#define PVR_MAX_FREELISTS  512u
#define PVR_MAX_HWRTS      512u
#define PVR_MAX_CONTEXTS   64u
#define PVR_BUFFER_MAX     (256ULL << 20)
#define PVR_CCCB_SIZE      65536u /* 64 KB (size_log2 = 16) */

#define PVR_VM_MAP_BUCKETS 256u

static inline uint32_t
pvr_vm_bucket(uint64_t device_addr)
{
	return ((uint32_t)(device_addr >> 14) ^ (uint32_t)(device_addr >> 22)) & (PVR_VM_MAP_BUCKETS - 1u);
}

struct pvr_bo {
	IOMemoryDescriptor *memory;
	MiniIOSurface      *surface;
	uint64_t            size;
	uint64_t            alloc_size;
	uint64_t            flags;
	uint32_t            map_refs;
	uint32_t            lru;
	bool                pooled;
	bool                evicting;
};

struct pvr_vm_mapping {
	uint64_t device_addr;
	uint64_t size;
	uint64_t bo_offset;
	uint32_t bo_handle;
	bool     used;
	int32_t  next;
};

struct pvr_vm_slot {
	struct pvr_vm_ctx     *vm;
	struct pvr_vm_mapping *maps;
	int32_t                map_head[PVR_VM_MAP_BUCKETS];
	int32_t                map_free;
};

struct pvr_freelist_slot {
	bool                       used;
	uint32_t                   fw_id;
	uint32_t                   initial_pages;
	uint32_t                   max_pages;
	uint32_t                   grow_pages;
	uint32_t                   grow_threshold;
	uint32_t                   current_pages;
	uint32_t                   ready_pages;
	uint32_t                   fl_bo_handle;
	uint32_t                   entry_off;
	uint64_t                   bo_off;
	uint64_t                   gpu_addr;
	IOBufferMemoryDescriptor  *pm_backing; /* physical PM pages */
	uint64_t                   pm_bytes;
	struct pvr_fw_obj          fw_obj;     /* rogue_fwif_freelist */
	uint64_t                   last_use_gen;
};

struct pvr_hwrt_slot {
	bool              used;
	uint32_t          width;
	uint32_t          height;
	uint32_t          samples;
	uint32_t          layers;
	uint32_t          fl_handles[2];
	struct pvr_fw_obj common_fw;
	struct pvr_fw_obj rt_fw[2];
	struct pvr_fw_obj srtc_fw[2];
	struct pvr_fw_obj raa_fw[2];
	struct pvr_queue_slot *last_fq[2];
	uint32_t          last_fseq[2];
};

struct pvr_queue_slot {
	bool              used;
	uint32_t          job_type;
	uint32_t          ctx_offset;
	uint32_t          woff;
	uint32_t          seqno;
	uint32_t          done_seq;
	struct pvr_fw_obj cccb_ctl;
	struct pvr_fw_obj cccb;
	struct pvr_fw_obj reg_state;
	struct pvr_fw_obj timeline_ufo;
};

struct pvr_ctx_slot {
	bool                  used;
	uint32_t              type;
	uint32_t              ctx_id;
	uint32_t              vm_handle;
	struct pvr_fw_obj     fw_ctx;
	struct pvr_queue_slot q[2]; /* RENDER: [0]=GEOM,[1]=FRAG; COMPUTE/XFER: [0] */
};

static IOLock *gPvrLock;
static IOLock *gPvrFenceLock;
struct pvr_fence_ent {
	uint64_t gen;
	volatile uint32_t *ufo;
	uint32_t seq;
	void *owner;
};
#define PVR_FENCE_RING_SIZE 256u
#define PVR_FENCE_RING_MASK (PVR_FENCE_RING_SIZE - 1u)
static struct pvr_fence_ent gPvrFences[PVR_FENCE_RING_SIZE];
static uint32_t gPvrFenceIdx;
static uint64_t gPvrFenceGen;
static uint32_t gPvrFenceWaiters;
static uint32_t gNextFwId = 1u;
static uint32_t gNextJobRef = 1u;

struct pvr_job_rec {
	uint32_t jref, type, ctx_id, hwrt, jf, slen;
	uint64_t a0, a1, a2;
};
static struct pvr_job_rec gLastJobs[8];
static uint32_t gLastJobIdx;

static void
pvr_rec_job(uint32_t jref, uint32_t type, uint32_t ctx_id, uint32_t hwrt,
    uint32_t jf, uint32_t slen, uint64_t a0, uint64_t a1, uint64_t a2)
{
	struct pvr_job_rec *r = &gLastJobs[gLastJobIdx++ & 7u];
	r->jref = jref; r->type = type; r->ctx_id = ctx_id; r->hwrt = hwrt;
	r->jf = jf; r->slen = slen; r->a0 = a0; r->a1 = a1; r->a2 = a2;
}

struct pvr_fl_rec {
	uint32_t id, init, max, grow, ready, cur, fw_addr;
	uint32_t bo_h, pfn0, pfn_last, bad_pfn, rd0, rd_last;
	uint64_t gpu_addr, bo_off, fl_pa0;
};
static struct pvr_fl_rec gLastFL[8];
static uint32_t gLastFLIdx;
static bool gLastFLDumped;
static uint32_t gFreeMappedCount;
static uint32_t gMapOverlapCount;

static void
pvr_dump_last_jobs(void)
{
	if (!gLastFLDumped) {
		gLastFLDumped = true;
		hakios_keep("HakiosPVR: VM_STATS free_mapped=%u map_overlap=%u",
		    gFreeMappedCount, gMapOverlapCount);
		for (uint32_t k = 0; k < 8u; k++) {
			uint32_t idx = (gLastFLIdx - 8u + k) & 7u;
			struct pvr_fl_rec *f = &gLastFL[idx];
			if (f->id != 0) {
				hakios_keep("HakiosPVR: LFL[%u] id=%u fw=%#x init=%u max=%u bo=%u off=%#llx va=%#llx pa0=%#llx pfn=%#x/%#x rd=%#x/%#x bad=%u",
				    k, f->id, f->fw_addr, f->init, f->max, f->bo_h,
				    (unsigned long long)f->bo_off, (unsigned long long)f->gpu_addr,
				    (unsigned long long)f->fl_pa0, f->pfn0, f->pfn_last,
				    f->rd0, f->rd_last, f->bad_pfn);
			}
		}
	}
	for (uint32_t k = 0; k < 8u; k++) {
		uint32_t idx = (gLastJobIdx - 8u + k) & 7u;
		struct pvr_job_rec *r = &gLastJobs[idx];
		if (r->jref != 0) {
			hakios_keep("HakiosPVR: LAST[%u] jref=%u t=%u ctx=%u hwrt=%u jf=%#x sl=%u a0=%#llx a1=%#llx a2=%#llx",
			    k, r->jref, r->type, r->ctx_id, r->hwrt, r->jf, r->slen,
			    (unsigned long long)r->a0, (unsigned long long)r->a1, (unsigned long long)r->a2);
		}
	}
}

/* ---- KCCB cleanup helper ---- */

static void
pvr_send_cleanup(uint32_t cleanup_type, uint32_t fw_addr)
{
	if (fw_addr == 0 || !mtk_pvr_ready()) {
		return;
	}
	uint32_t cmd[PVR_CCB_CMD_SIZE / 4u];
	bzero(cmd, sizeof(cmd));
	cmd[0] = PVR_KCCB_CMD_CLEANUP;
	cmd[2] = cleanup_type;
	cmd[3] = fw_addr;
	uint32_t rtn = 0;
	bool clean = false;
	for (unsigned tries = 0; tries < 8u; tries++) {
		if (mtk_pvr_kccb_send_and_wait(cmd, &rtn, 200u) && (rtn & 2u) == 0) {
			clean = true;
			break;
		}
		mtk_pvr_wait_irq(10u);
	}
	if (!clean) {
		hakios_keep("HakiosPVR: cleanup t=%u fw=%#x busy/fail rtn=%#x", cleanup_type, fw_addr, rtn);
	}
}

static void
pvr_send_cleanup_pair(uint32_t cleanup_type, uint32_t fw_a, uint32_t fw_b)
{
	if (!mtk_pvr_ready()) {
		return;
	}
	if (fw_a == 0 || fw_b == 0) {
		pvr_send_cleanup(cleanup_type, fw_a);
		pvr_send_cleanup(cleanup_type, fw_b);
		return;
	}
	uint32_t cmd_a[PVR_CCB_CMD_SIZE / 4u], cmd_b[PVR_CCB_CMD_SIZE / 4u];
	bzero(cmd_a, sizeof(cmd_a));
	bzero(cmd_b, sizeof(cmd_b));
	cmd_a[0] = PVR_KCCB_CMD_CLEANUP;
	cmd_a[2] = cleanup_type;
	cmd_a[3] = fw_a;
	cmd_b[0] = PVR_KCCB_CMD_CLEANUP;
	cmd_b[2] = cleanup_type;
	cmd_b[3] = fw_b;

	uint32_t sa = 0, sb = 0, ra = 0, rb = 0;
	bool sent_a = mtk_pvr_kccb_send_async(cmd_a, &sa);
	bool sent_b = mtk_pvr_kccb_send_async(cmd_b, &sb);
	bool ok_a = sent_a && mtk_pvr_kccb_wait_slot(sa, &ra, 200u) && (ra & 2u) == 0;
	bool ok_b = sent_b && mtk_pvr_kccb_wait_slot(sb, &rb, 200u) && (rb & 2u) == 0;
	if (!ok_a) {
		pvr_send_cleanup(cleanup_type, fw_a);
	}
	if (!ok_b) {
		pvr_send_cleanup(cleanup_type, fw_b);
	}
}

/* ---- CCCB ring helpers ---- */

static bool
pvr_cccb_wait_space(struct pvr_queue_slot *q, uint32_t needed)
{
	struct rogue_fwif_cccb_ctl *ctl = (struct rogue_fwif_cccb_ctl *)q->cccb_ctl.va;
	if (ctl == NULL || needed >= PVR_CCCB_SIZE) {
		return false;
	}
	uint32_t mask = PVR_CCCB_SIZE - 1u;
	uint64_t start = 0, limit = 0;
	uint32_t spins = 0;
	for (;;) {
		__asm__ volatile("dmb ld" ::: "memory");
		uint32_t r = ctl->read_offset & mask;
		uint32_t w = q->woff & mask;
		uint32_t avail = (r - w - 1u) & mask;
		if (avail >= needed) {
			return true;
		}
		if (spins == 0) {
			clock_get_uptime(&start);
			nanoseconds_to_absolutetime(5000ULL * NSEC_PER_MSEC, &limit);
		}
		if (spins < 24u) {
			spins++;
			delay(2);
			continue;
		}
		uint64_t now;
		clock_get_uptime(&now);
		if (now - start >= limit) {
			hakios_keep("HakiosPVR: CCCB space timeout w=%u r=%u need=%u", w, r, needed);
			return false;
		}
		uint32_t irqs = mtk_pvr_irq_count();
		mtk_pvr_wait_irq_since(irqs, 1u);
	}
}

static bool
pvr_cccb_write(struct pvr_queue_slot *q, uint32_t cmd_type, const void *data, uint32_t data_sz,
    uint32_t ext_ref, uint32_t int_ref)
{
	uint32_t aligned_sz = (data_sz + 7u) & ~7u;
	uint32_t total = (uint32_t)sizeof(struct rogue_fwif_ccb_cmd_header) + aligned_sz;
	uint32_t pad_sz = (uint32_t)sizeof(struct rogue_fwif_ccb_cmd_header);
	uint32_t rem = PVR_CCCB_SIZE - q->woff;

	if (total + pad_sz > PVR_CCCB_SIZE) {
		return false;
	}
	uint32_t need = (rem < total + pad_sz) ? (rem + total) : total;
	if (!pvr_cccb_wait_space(q, need)) {
		return false;
	}
	if (rem < total + pad_sz) {
		struct rogue_fwif_ccb_cmd_header pad;
		bzero(&pad, sizeof(pad));
		pad.cmd_type = PVR_CCB_CMD_PADDING;
		pad.cmd_size = rem - pad_sz;
		memcpy((uint8_t *)q->cccb.va + q->woff, &pad, sizeof(pad));
		__asm__ volatile("dsb st" ::: "memory");
		q->woff = 0;
	}
	struct rogue_fwif_ccb_cmd_header hdr;
	bzero(&hdr, sizeof(hdr));
	hdr.cmd_type = cmd_type;
	hdr.cmd_size = aligned_sz;
	hdr.ext_job_ref = ext_ref;
	hdr.int_job_ref = int_ref;

	uint8_t *dst = (uint8_t *)q->cccb.va + q->woff;
	memcpy(dst, &hdr, sizeof(hdr));
	if (data != NULL && data_sz > 0) {
		memcpy(dst + sizeof(hdr), data, data_sz);
		if (aligned_sz > data_sz) {
			bzero(dst + sizeof(hdr) + data_sz, aligned_sz - data_sz);
		}
	}
	__asm__ volatile("dsb st" ::: "memory");
	q->woff += total;
	return true;
}

static bool
pvr_wait_ufo(struct pvr_queue_slot *q, uint32_t want_seq, uint32_t timeout_ms)
{
	uint64_t start, now, limit;
	clock_get_uptime(&start);
	nanoseconds_to_absolutetime((uint64_t)timeout_ms * NSEC_PER_MSEC, &limit);
	volatile uint32_t *ufo = (volatile uint32_t *)q->timeline_ufo.va;
	uint32_t spins = 0;
	for (;;) {
		uint32_t irqs = mtk_pvr_irq_count();
		__asm__ volatile("dmb ld" ::: "memory");
		uint32_t cur = *ufo;
		if ((int32_t)(cur - want_seq) >= 0) {
			return true;
		}
		if (spins < 24u) {
			spins++;
			delay(2);
			continue;
		}
		clock_get_uptime(&now);
		if (now - start >= limit) {
			return false;
		}
		mtk_pvr_wait_irq_since(irqs, 1u);
	}
}

static void
pvr_query_done_gen(uint64_t *done_out, uint64_t *cur_out)
{
	if (gPvrFenceLock == NULL) {
		*done_out = 0;
		*cur_out = 0;
		return;
	}
	IOLockLock(gPvrFenceLock);
	uint64_t cur = gPvrFenceGen;
	uint64_t min_pending = cur + 1ULL;
	for (uint32_t i = 0; i < PVR_FENCE_RING_SIZE; i++) {
		struct pvr_fence_ent *fe = &gPvrFences[i];
		if (fe->gen != 0 && fe->ufo != NULL) {
			__asm__ volatile("dmb ld" ::: "memory");
			if ((int32_t)(*fe->ufo - fe->seq) < 0 && fe->gen < min_pending) {
				min_pending = fe->gen;
			}
		}
	}
	IOLockUnlock(gPvrFenceLock);
	*done_out = min_pending - 1ULL;
	*cur_out = cur;
}

extern "C" uint64_t
hakios_pvr_capture_fence(void)
{
	if (gPvrFenceLock == NULL) {
		return 0;
	}
	IOLockLock(gPvrFenceLock);
	uint64_t g = gPvrFenceGen;
	IOLockUnlock(gPvrFenceLock);
	return g;
}

extern "C" void
hakios_pvr_wait_fence(uint64_t target_gen, uint32_t timeout_ms)
{
	if (target_gen == 0 || gPvrFenceLock == NULL) {
		return;
	}
	struct {
		volatile uint32_t *ufo;
		uint32_t seq;
	} snap[64];
	uint32_t n = 0;
	IOLockLock(gPvrFenceLock);
	for (uint32_t i = 0; i < PVR_FENCE_RING_SIZE; i++) {
		if (gPvrFences[i].gen != 0 && gPvrFences[i].gen <= target_gen &&
		    gPvrFences[i].ufo != NULL) {
			volatile uint32_t *u = gPvrFences[i].ufo;
			uint32_t s = gPvrFences[i].seq;
			bool merged = false;
			for (uint32_t k = 0; k < n; k++) {
				if (snap[k].ufo == u) {
					if ((int32_t)(s - snap[k].seq) > 0) {
						snap[k].seq = s;
					}
					merged = true;
					break;
				}
			}
			if (!merged && n < 64u) {
				snap[n].ufo = u;
				snap[n].seq = s;
				n++;
			}
		}
	}
	if (n == 0) {
		IOLockUnlock(gPvrFenceLock);
		return;
	}
	gPvrFenceWaiters++;
	IOLockUnlock(gPvrFenceLock);

	uint64_t start, now, limit;
	clock_get_uptime(&start);
	nanoseconds_to_absolutetime((uint64_t)timeout_ms * NSEC_PER_MSEC, &limit);
	uint32_t spins = 0;
	for (uint32_t i = 0; i < n; i++) {
		volatile uint32_t *ufo = snap[i].ufo;
		uint32_t want = snap[i].seq;
		for (;;) {
			uint32_t irqs = mtk_pvr_irq_count();
			__asm__ volatile("dmb ld" ::: "memory");
			if ((int32_t)(*ufo - want) >= 0) {
				break;
			}
			if (spins < 24u) {
				spins++;
				delay(2);
				continue;
			}
			clock_get_uptime(&now);
			if (now - start >= limit) {
				goto done;
			}
			mtk_pvr_wait_irq_since(irqs, 1u);
		}
	}
done:
	IOLockLock(gPvrFenceLock);
	if (--gPvrFenceWaiters == 0) {
		IOLockWakeup(gPvrFenceLock, &gPvrFenceWaiters, false);
	}
	IOLockUnlock(gPvrFenceLock);
}

/* ---- IOService ---- */

class HakiosPVR : public IOService
{
	OSDeclareDefaultStructors(HakiosPVR);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosPVR, IOService);

bool
HakiosPVR::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	PE_parse_boot_argn("pvr_stats", &gPvrStats, sizeof(gPvrStats));
	setProperty(kIOUserClientClassKey, "HakiosPVRUserClient");
	setName("HakiosPVR");
	registerService();
	return true;
}

void
HakiosPVRStart(void)
{
	IOService *provider = IOService::getPlatform();
	HakiosPVR *gpu;

	gPvrLock = IOLockAlloc();
	gPvrFenceLock = IOLockAlloc();
	gpu = OSTypeAlloc(HakiosPVR);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		hakios_keep("HakiosPVR: cannot create IOService");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		hakios_keep("HakiosPVR: IOService failed to start");
	}
	gpu->release();
	hakios_keep("HakiosPVR: IOService registered (PowerVR GE8320 ready for userland)");
}

/* ---- IOUserClient ---- */

#define PVR_BO_POOL_MAX     192u
#define PVR_BO_POOL_MAX_SZ  (8ULL << 20)
#define PVR_BO_POOL_LIMIT   (48ULL << 20)
#define PVR_HWRT_POOL_MAX   48u
#define PVR_FL_POOL_MAX     48u

struct pvr_hwrt_pool_ent {
	struct pvr_fw_obj common_fw;
	struct pvr_fw_obj rt_fw[2];
};

struct pvr_fl_pool_ent {
	struct pvr_fw_obj         fw_obj;
	IOBufferMemoryDescriptor *pm_backing;
	uint64_t                  pm_bytes;
};

class HakiosPVRUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosPVRUserClient);

	struct pvr_bo            *fBuffers;
	struct pvr_vm_slot       *fVmSlots;
	struct pvr_freelist_slot *fFreeLists;
	struct pvr_hwrt_slot     *fHwrts;
	struct pvr_ctx_slot      *fCtxs;
	uint16_t                  fBoPoolIdx[PVR_BO_POOL_MAX];
	uint32_t                  fBoPoolCnt;
	uint64_t                  fBoPoolBytes;
	uint32_t                  fBoPoolLru;
	struct pvr_hwrt_pool_ent  fHwrtPool[PVR_HWRT_POOL_MAX];
	uint32_t                  fHwrtPoolCnt;
	struct pvr_fl_pool_ent    fFlPool[PVR_FL_POOL_MAX];
	uint32_t                  fFlPoolCnt;
	uint32_t                  fNextBuffer;
	uint32_t                  fRequests;
	uint32_t                  fHwrtCreates;
	uint32_t                  fHwrtDestroys;
	uint32_t                  fFlCreates;
	uint32_t                  fFlDestroys;
	uint32_t                  fHwrtHighWater;
	uint32_t                  fClientSubmits;

	void logPoolState(const char *tag);

	struct pvr_bo *getBO(uint32_t handle);
	void freeBO(struct pvr_bo *b, uint32_t *evict = NULL, uint32_t *evict_cnt = NULL, uint32_t evict_max = 0);
	void destroyVmSlot(struct pvr_vm_slot *vs);
	void destroyFreeListSlot(struct pvr_freelist_slot *fl);
	void destroyHwrtSlot(struct pvr_hwrt_slot *hw);
	void destroyQueueSlot(struct pvr_queue_slot *q, uint32_t fw_ctx_addr);
	void destroyCtxSlot(struct pvr_ctx_slot *ctx);
	void emitCrossQueueFences(struct pvr_queue_slot *dst_q, struct pvr_queue_slot *skip_q);
	bool waitAllQueuesIdle(uint32_t timeout_ms, bool poll_only);
	bool waitVmQueuesIdle(uint32_t vm_handle, uint32_t timeout_ms);
	void reconstructPendingFreeLists(void);
	bool initQueueSlot(struct pvr_queue_slot *q, uint32_t job_type, uint32_t ctx_offset,
	    uint32_t fw_mem_ctx_addr, uint32_t priority, uint32_t ctx_id,
	    uint64_t callstack_addr, struct rogue_fwif_fwcommoncontext *cctx);

	IOReturn handleDevQuery(struct drm_pvr_ioctl_dev_query_args *args);
	IOReturn handleCreateBO(struct drm_pvr_ioctl_create_bo_args *args);
	IOReturn handleVmMap(struct drm_pvr_ioctl_vm_map_args *args);
	IOReturn handleVmUnmap(struct drm_pvr_ioctl_vm_unmap_args *args);
	IOReturn handleCreateFreeList(struct drm_pvr_ioctl_create_free_list_args *args);
	IOReturn handleCreateHwrt(struct drm_pvr_ioctl_create_hwrt_dataset_args *args);
	IOReturn handleCreateContext(struct drm_pvr_ioctl_create_context_args *args);
	IOReturn handleSubmitJobs(struct drm_pvr_ioctl_submit_jobs_args *args);
	IOReturn handleSurface(struct hakios_pvr_surface *req);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosPVRUserClient, IOUserClient);

bool
HakiosPVRUserClient::start(IOService *provider)
{
	if (!mtk_pvr_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers   = IONewZero(struct pvr_bo, PVR_MAX_BUFFERS);
	fVmSlots   = IONewZero(struct pvr_vm_slot, PVR_MAX_VM_CTXS);
	fFreeLists = IONewZero(struct pvr_freelist_slot, PVR_MAX_FREELISTS);
	fHwrts     = IONewZero(struct pvr_hwrt_slot, PVR_MAX_HWRTS);
	fCtxs      = IONewZero(struct pvr_ctx_slot, PVR_MAX_CONTEXTS);
	if (!fBuffers || !fVmSlots || !fFreeLists || !fHwrts || !fCtxs) {
		return false;
	}
	OSIncrementAtomic((SInt32 *)&gPvrClients);
	return true;
}

struct pvr_bo *
HakiosPVRUserClient::getBO(uint32_t handle)
{
	if (handle == 0 || handle > PVR_MAX_BUFFERS) {
		return NULL;
	}
	struct pvr_bo *b = &fBuffers[handle - 1u];
	if (b->memory == NULL || b->pooled || b->evicting) {
		return NULL;
	}
	return b;
}

void
HakiosPVRUserClient::freeBO(struct pvr_bo *b, uint32_t *evict, uint32_t *evict_cnt, uint32_t evict_max)
{
	uint32_t handle = (fBuffers != NULL) ? (uint32_t)(b - fBuffers) + 1u : 0u;
	if (b->map_refs != 0 && handle != 0 && fVmSlots != NULL) {
		(void)waitAllQueuesIdle(5000u, false);
		for (uint32_t v = 0; v < PVR_MAX_VM_CTXS; v++) {
			struct pvr_vm_slot *vs = &fVmSlots[v];
			if (vs->vm == NULL || vs->maps == NULL) {
				continue;
			}
			for (uint32_t bi = 0; bi < PVR_VM_MAP_BUCKETS; bi++) {
				int32_t *pp = &vs->map_head[bi];
				while (*pp >= 0) {
					int32_t idx = *pp;
					if (vs->maps[idx].used && vs->maps[idx].bo_handle == handle) {
						if (gFreeMappedCount < 8u) {
							hakios_keep("HakiosPVR: FREE_MAPPED_BO h=%u vm=%u va=%#llx sz=%#llx",
							    handle, v + 1u,
							    (unsigned long long)vs->maps[idx].device_addr,
							    (unsigned long long)vs->maps[idx].size);
						}
						gFreeMappedCount++;
						mtk_pvr_vm_unmap(vs->vm, vs->maps[idx].device_addr, vs->maps[idx].size);
						vs->maps[idx].used = false;
						*pp = vs->maps[idx].next;
						vs->maps[idx].next = vs->map_free;
						vs->map_free = idx;
					} else {
						pp = &vs->maps[idx].next;
					}
				}
			}
		}
	}
	b->map_refs = 0;
	if (evict != NULL && evict_cnt != NULL && evict_max >= 2u && b->memory != NULL) {
		IOBufferMemoryDescriptor *buf = OSDynamicCast(IOBufferMemoryDescriptor, b->memory);
		uint64_t pool_sz = b->alloc_size ? b->alloc_size : b->size;
		if (buf != NULL && b->surface == NULL && pool_sz <= PVR_BO_POOL_MAX_SZ) {
			while ((fBoPoolBytes + pool_sz > PVR_BO_POOL_LIMIT || fBoPoolCnt >= PVR_BO_POOL_MAX) &&
			    *evict_cnt < evict_max - 1u) {
				int oldest = -1;
				for (uint32_t pi = 0; pi < fBoPoolCnt; pi++) {
					struct pvr_bo *pb = &fBuffers[fBoPoolIdx[pi]];
					if (oldest < 0 ||
					    (int32_t)(pb->lru - fBuffers[fBoPoolIdx[oldest]].lru) < 0) {
						oldest = (int)pi;
					}
				}
				if (oldest < 0) break;
				uint32_t oidx = fBoPoolIdx[oldest];
				struct pvr_bo *ob = &fBuffers[oidx];
				uint64_t osz = ob->alloc_size ? ob->alloc_size : ob->size;
				fBoPoolBytes -= osz;
				fBoPoolIdx[oldest] = fBoPoolIdx[--fBoPoolCnt];
				ob->pooled = false;
				ob->evicting = true;
				evict[(*evict_cnt)++] = oidx + 1u;
			}
			if (fBoPoolBytes + pool_sz <= PVR_BO_POOL_LIMIT && fBoPoolCnt < PVR_BO_POOL_MAX) {
				b->pooled = true;
				b->evicting = false;
				b->lru = ++fBoPoolLru;
				fBoPoolBytes += pool_sz;
				fBoPoolIdx[fBoPoolCnt++] = (uint16_t)(handle - 1u);
				return;
			}
		}
		/* Non-poolable or eviction batch full: defer release until userspace unmaps. */
		b->pooled = false;
		b->evicting = true;
		evict[(*evict_cnt)++] = handle;
		return;
	}
	if (b->memory != NULL) {
		b->memory->release();
	}
	if (b->surface != NULL) {
		MiniIOSurfaceDrop(b->surface);
	}
	bzero(b, sizeof(*b));
}

void
HakiosPVRUserClient::destroyVmSlot(struct pvr_vm_slot *vs)
{
	if (vs->maps != NULL) {
		IODelete(vs->maps, struct pvr_vm_mapping, PVR_MAX_VM_MAPS);
		vs->maps = NULL;
	}
	if (vs->vm != NULL) {
		mtk_pvr_vm_destroy(vs->vm);
		vs->vm = NULL;
	}
}

void
HakiosPVRUserClient::logPoolState(const char *tag)
{
	uint32_t nh = 0, nf = 0, nc = 0, nv = 0, nb = 0;
	for (uint32_t i = 0; fHwrts && i < PVR_MAX_HWRTS; i++) nh += fHwrts[i].used != 0;
	for (uint32_t i = 0; fFreeLists && i < PVR_MAX_FREELISTS; i++) nf += fFreeLists[i].used != 0;
	for (uint32_t i = 0; fCtxs && i < PVR_MAX_CONTEXTS; i++) nc += fCtxs[i].used != 0;
	for (uint32_t i = 0; fVmSlots && i < PVR_MAX_VM_CTXS; i++) nv += fVmSlots[i].vm != NULL;
	for (uint32_t i = 0; fBuffers && i < PVR_MAX_BUFFERS; i++) nb += fBuffers[i].memory != NULL;
	hakios_keep("HakiosPVR: %s hwrt=%u fl=%u ctx=%u vm=%u bo=%u hwrtPool=%u fwPages=%u hC=%u hD=%u fC=%u fD=%u",
	    tag, nh, nf, nc, nv, nb, fHwrtPoolCnt, mtk_pvr_fw_used_pages(),
	    fHwrtCreates, fHwrtDestroys, fFlCreates, fFlDestroys);
}

void
HakiosPVRUserClient::destroyFreeListSlot(struct pvr_freelist_slot *fl)
{
	if (!fl->used) {
		return;
	}
	fFlDestroys++;
	if (fl->last_use_gen != 0) {
		uint64_t done = 0, cur = 0;
		pvr_query_done_gen(&done, &cur);
		if (fl->last_use_gen > done) {
			hakios_pvr_wait_fence(fl->last_use_gen, 5000u);
		}
	}
	pvr_send_cleanup(PVR_CLEANUP_FREELIST, fl->fw_obj.fw_addr);
	if (fl->pm_backing != NULL && fl->fw_obj.va != 0 &&
	    fl->pm_bytes > 0 && fl->pm_bytes <= (256u * 1024u) &&
	    fFlPoolCnt < PVR_FL_POOL_MAX) {
		struct pvr_fl_pool_ent *e = &fFlPool[fFlPoolCnt++];
		e->fw_obj = fl->fw_obj;
		e->pm_backing = fl->pm_backing;
		e->pm_bytes = fl->pm_bytes;
	} else {
		mtk_pvr_fw_free_obj(&fl->fw_obj);
		OSSafeReleaseNULL(fl->pm_backing);
	}
	bzero(fl, sizeof(*fl));
}

void
HakiosPVRUserClient::destroyHwrtSlot(struct pvr_hwrt_slot *hw)
{
	if (!hw->used) {
		return;
	}
	fHwrtDestroys++;
	for (int i = 0; i < 2; i++) {
		if (hw->last_fq[i] != NULL) {
			(void)pvr_wait_ufo(hw->last_fq[i], hw->last_fseq[i], 5000u);
			hw->last_fq[i]->done_seq = *(volatile uint32_t *)hw->last_fq[i]->timeline_ufo.va;
		}
	}
	pvr_send_cleanup_pair(PVR_CLEANUP_HWRTDATA, hw->rt_fw[1].fw_addr, hw->rt_fw[0].fw_addr);
	if (hw->layers == 1u &&
	    hw->common_fw.va != 0 && hw->rt_fw[0].va != 0 && hw->rt_fw[1].va != 0 &&
	    hw->raa_fw[0].va == 0 && hw->raa_fw[1].va == 0 &&
	    hw->srtc_fw[0].va == 0 && hw->srtc_fw[1].va == 0 &&
	    fHwrtPoolCnt < PVR_HWRT_POOL_MAX) {
		struct pvr_hwrt_pool_ent *e = &fHwrtPool[fHwrtPoolCnt++];
		e->common_fw = hw->common_fw;
		e->rt_fw[0] = hw->rt_fw[0];
		e->rt_fw[1] = hw->rt_fw[1];
	} else {
		for (int i = 1; i >= 0; i--) {
			mtk_pvr_fw_free_obj(&hw->rt_fw[i]);
			mtk_pvr_fw_free_obj(&hw->raa_fw[i]);
			mtk_pvr_fw_free_obj(&hw->srtc_fw[i]);
		}
		mtk_pvr_fw_free_obj(&hw->common_fw);
	}
	bzero(hw, sizeof(*hw));
}

void
HakiosPVRUserClient::destroyQueueSlot(struct pvr_queue_slot *q, uint32_t fw_ctx_addr)
{
	if (!q->used) {
		return;
	}
	if (fw_ctx_addr != 0) {
		pvr_send_cleanup(PVR_CLEANUP_FWCOMMONCONTEXT, fw_ctx_addr + q->ctx_offset);
	}
	if (gPvrFenceLock != NULL) {
		IOLockLock(gPvrFenceLock);
		while (gPvrFenceWaiters > 0) {
			IOLockSleep(gPvrFenceLock, &gPvrFenceWaiters, THREAD_UNINT);
		}
		for (uint32_t i = 0; i < PVR_FENCE_RING_SIZE; i++) {
			if (gPvrFences[i].owner == q) {
				bzero(&gPvrFences[i], sizeof(gPvrFences[i]));
			}
		}
		IOLockUnlock(gPvrFenceLock);
	}
	mtk_pvr_fw_free_obj(&q->timeline_ufo);
	mtk_pvr_fw_free_obj(&q->reg_state);
	mtk_pvr_fw_free_obj(&q->cccb);
	mtk_pvr_fw_free_obj(&q->cccb_ctl);
	bzero(q, sizeof(*q));
}

void
HakiosPVRUserClient::emitCrossQueueFences(struct pvr_queue_slot *dst_q, struct pvr_queue_slot *skip_q)
{
	if (fCtxs == NULL) {
		return;
	}
	for (uint32_t c = 0; c < PVR_MAX_CONTEXTS; c++) {
		if (!fCtxs[c].used) continue;
		for (uint32_t qi = 0; qi < 2u; qi++) {
			struct pvr_queue_slot *oq = &fCtxs[c].q[qi];
			if (!oq->used || oq == dst_q || oq == skip_q ||
			    (int32_t)(oq->seqno - oq->done_seq) <= 0) {
				continue;
			}
			volatile uint32_t *ou = (volatile uint32_t *)oq->timeline_ufo.va;
			__asm__ volatile("dmb ld" ::: "memory");
			uint32_t ocur = *ou;
			oq->done_seq = ocur;
			if ((int32_t)(ocur - oq->seqno) < 0) {
				struct rogue_fwif_ufo dep = { oq->timeline_ufo.fw_addr, oq->seqno };
				pvr_cccb_write(dst_q, PVR_CCB_CMD_FENCE_PR, &dep, sizeof(dep), 0, 0);
			}
		}
	}
}

bool
HakiosPVRUserClient::waitAllQueuesIdle(uint32_t timeout_ms, bool poll_only)
{
	if (fCtxs == NULL) {
		return true;
	}
	for (uint32_t c = 0; c < PVR_MAX_CONTEXTS; c++) {
		if (!fCtxs[c].used) continue;
		for (uint32_t qi = 0; qi < 2u; qi++) {
			struct pvr_queue_slot *q = &fCtxs[c].q[qi];
			if (!q->used || (int32_t)(q->seqno - q->done_seq) <= 0) continue;
			volatile uint32_t *ufo = (volatile uint32_t *)q->timeline_ufo.va;
			__asm__ volatile("dmb ld" ::: "memory");
			uint32_t cur = *ufo;
			if ((int32_t)(cur - q->seqno) >= 0) {
				q->done_seq = cur;
				continue;
			}
			if (poll_only) {
				return false;
			}
			bool ok = pvr_wait_ufo(q, q->seqno, timeout_ms);
			if (ok) {
				__asm__ volatile("dmb ld" ::: "memory");
				q->done_seq = *ufo;
			} else {
				hakios_keep("HakiosPVR: waitAll timeout ctx=%u q=%u cur=%u want=%u",
				    c, qi, *ufo, q->seqno);
				return false;
			}
		}
	}
	return true;
}

bool
HakiosPVRUserClient::waitVmQueuesIdle(uint32_t vm_handle, uint32_t timeout_ms)
{
	if (fCtxs == NULL) {
		return true;
	}
	for (uint32_t c = 0; c < PVR_MAX_CONTEXTS; c++) {
		if (!fCtxs[c].used || fCtxs[c].vm_handle != vm_handle) continue;
		for (uint32_t qi = 0; qi < 2u; qi++) {
			struct pvr_queue_slot *q = &fCtxs[c].q[qi];
			if (!q->used || (int32_t)(q->seqno - q->done_seq) <= 0) continue;
			volatile uint32_t *ufo = (volatile uint32_t *)q->timeline_ufo.va;
			__asm__ volatile("dmb ld" ::: "memory");
			uint32_t cur = *ufo;
			if ((int32_t)(cur - q->seqno) >= 0) {
				q->done_seq = cur;
				continue;
			}
			bool ok = pvr_wait_ufo(q, q->seqno, timeout_ms);
			if (ok) {
				__asm__ volatile("dmb ld" ::: "memory");
				q->done_seq = *ufo;
			} else {
				hakios_keep("HakiosPVR: waitVm timeout vm=%u ctx=%u q=%u cur=%u want=%u",
				    vm_handle, c, qi, *ufo, q->seqno);
				return false;
			}
		}
	}
	return true;
}

void
HakiosPVRUserClient::destroyCtxSlot(struct pvr_ctx_slot *ctx)
{
	if (!ctx->used) {
		return;
	}
	(void)waitAllQueuesIdle(5000u, false);
	if (fHwrts != NULL) {
		for (uint32_t h = 0; h < PVR_MAX_HWRTS; h++) {
			for (int i = 0; i < 2; i++) {
				if (fHwrts[h].last_fq[i] == &ctx->q[0] ||
				    fHwrts[h].last_fq[i] == &ctx->q[1]) {
					fHwrts[h].last_fq[i] = NULL;
					fHwrts[h].last_fseq[i] = 0;
				}
			}
		}
	}
	destroyQueueSlot(&ctx->q[1], ctx->fw_ctx.fw_addr);
	destroyQueueSlot(&ctx->q[0], ctx->fw_ctx.fw_addr);
	mtk_pvr_fw_free_obj(&ctx->fw_ctx);
	bzero(ctx, sizeof(*ctx));
}

/* ---- DEV_QUERY ---- */

IOReturn
HakiosPVRUserClient::handleDevQuery(struct drm_pvr_ioctl_dev_query_args *args)
{
	switch (args->type) {
	case 0: { /* GPU_INFO */
		struct drm_pvr_dev_query_gpu_info info;
		bzero(&info, sizeof(info));
		if (args->pointer == 0) {
			args->size = sizeof(info);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(info)) {
			return kIOReturnBadArgument;
		}
		info.gpu_id = mtk_pvr_bvnc_packed();
		info.num_phantoms = 1u;
		if (copyout(&info, (user_addr_t)args->pointer, sizeof(info)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(info);
		return kIOReturnSuccess;
	}
	case 1: { /* RUNTIME_INFO */
		struct drm_pvr_dev_query_runtime_info info;
		bzero(&info, sizeof(info));
		if (args->pointer == 0) {
			args->size = sizeof(info);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(info)) {
			return kIOReturnBadArgument;
		}
		info.free_list_min_pages = 40ULL;
		info.free_list_max_pages = 524288ULL;
		info.common_store_alloc_region_size = 13312u;
		info.common_store_partition_space_size = 5120u;
		info.max_coeffs = 5120u;
		info.cdm_max_local_mem_size_regs = 4096u;
		if (copyout(&info, (user_addr_t)args->pointer, sizeof(info)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(info);
		return kIOReturnSuccess;
	}
	case 2: { /* QUIRKS_GET */
		struct drm_pvr_dev_query_quirks q;
		static const uint32_t quirks[1] = { 49927u };
		if (args->pointer == 0) {
			args->size = sizeof(q);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(q) || copyin((user_addr_t)args->pointer, &q, sizeof(q)) != 0) {
			return kIOReturnBadArgument;
		}
		if (q.quirks != 0) {
			if (q.count < 1u) {
				return kIOReturnNoSpace;
			}
			if (copyout(quirks, (user_addr_t)q.quirks, sizeof(quirks)) != 0) {
				return kIOReturnVMError;
			}
			q.musthave_count = 1u;
		}
		q.count = 1u;
		if (copyout(&q, (user_addr_t)args->pointer, sizeof(q)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(q);
		return kIOReturnSuccess;
	}
	case 3: { /* ENHANCEMENTS_GET */
		struct drm_pvr_dev_query_enhancements q;
		static const uint32_t enh[1] = { 35421u };
		if (args->pointer == 0) {
			args->size = sizeof(q);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(q) || copyin((user_addr_t)args->pointer, &q, sizeof(q)) != 0) {
			return kIOReturnBadArgument;
		}
		if (q.enhancements != 0) {
			if (q.count < 1u) {
				return kIOReturnNoSpace;
			}
			if (copyout(enh, (user_addr_t)q.enhancements, sizeof(enh)) != 0) {
				return kIOReturnVMError;
			}
		}
		q.count = 1u;
		if (copyout(&q, (user_addr_t)args->pointer, sizeof(q)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(q);
		return kIOReturnSuccess;
	}
	case 4: { /* HEAP_INFO_GET */
		struct drm_pvr_dev_query_heap_info q;
		if (args->pointer == 0) {
			args->size = sizeof(q);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(q) || copyin((user_addr_t)args->pointer, &q, sizeof(q)) != 0) {
			return kIOReturnBadArgument;
		}
		if (q.heaps.array == 0) {
			q.heaps.count = 6u;
			q.heaps.stride = sizeof(struct drm_pvr_heap);
		} else {
			uint32_t cnt = q.heaps.count < 6u ? q.heaps.count : 6u;
			uint32_t stride = q.heaps.stride ? q.heaps.stride : sizeof(struct drm_pvr_heap);
			size_t cp = stride < sizeof(struct drm_pvr_heap) ? stride : sizeof(struct drm_pvr_heap);
			for (uint32_t i = 0; i < cnt; i++) {
				if (copyout(&kGe8320Heaps[i], (user_addr_t)(q.heaps.array + (uint64_t)i * stride), cp) != 0) {
					return kIOReturnVMError;
				}
			}
			q.heaps.count = cnt;
		}
		if (copyout(&q, (user_addr_t)args->pointer, sizeof(q)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(q);
		return kIOReturnSuccess;
	}
	case 5: { /* STATIC_DATA_AREAS_GET */
		struct drm_pvr_dev_query_static_data_areas q;
		if (args->pointer == 0) {
			args->size = sizeof(q);
			return kIOReturnSuccess;
		}
		if (args->size < sizeof(q) || copyin((user_addr_t)args->pointer, &q, sizeof(q)) != 0) {
			return kIOReturnBadArgument;
		}
		if (q.static_data_areas.array == 0) {
			q.static_data_areas.count = 5u;
			q.static_data_areas.stride = sizeof(struct drm_pvr_static_data_area);
		} else {
			uint32_t cnt = q.static_data_areas.count < 5u ? q.static_data_areas.count : 5u;
			uint32_t stride = q.static_data_areas.stride ? q.static_data_areas.stride : sizeof(struct drm_pvr_static_data_area);
			size_t cp = stride < sizeof(struct drm_pvr_static_data_area) ? stride : sizeof(struct drm_pvr_static_data_area);
			for (uint32_t i = 0; i < cnt; i++) {
				if (copyout(&kGe8320StaticAreas[i],
				    (user_addr_t)(q.static_data_areas.array + (uint64_t)i * stride), cp) != 0) {
					return kIOReturnVMError;
				}
			}
			q.static_data_areas.count = cnt;
		}
		if (copyout(&q, (user_addr_t)args->pointer, sizeof(q)) != 0) {
			return kIOReturnVMError;
		}
		args->size = sizeof(q);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnBadArgument;
	}
}

/* ---- BO & VM ---- */

static uint64_t gStatSubCnt, gStatPaired, gStatTripled, gStatSingle, gStatAsyncSingle, gStatHwFence, gStatWaitBp;
static uint64_t gStatSubUs, gStatWaitUs, gStatMmuCnt, gStatMmuUs, gStatMaxWaitUs;
static uint64_t gStatMapCnt, gStatMapUs;
static uint64_t gIoCnt[8], gIoUs[8], gIoLockWaitUs, gIoMaxSubUs;
static uint64_t gBoHit, gBoMiss, gBoZeroUs;
static inline uint64_t
pvr_now_us(void)
{
	uint64_t abs_t, ns;
	clock_get_uptime(&abs_t);
	absolutetime_to_nanoseconds(abs_t, &ns);
	return ns / 1000ULL;
}

IOReturn
HakiosPVRUserClient::handleCreateBO(struct drm_pvr_ioctl_create_bo_args *args)
{
	uint64_t size = round_page_64(args->size);
	if (args->_padding_c != 0 || size == 0 || size > PVR_BUFFER_MAX || (args->flags & ~DRM_PVR_BO_FLAGS_MASK) != 0) {
		return kIOReturnBadArgument;
	}
	struct pvr_bo *slot = NULL;
	uint32_t handle = 0;
	IOBufferMemoryDescriptor *mem = NULL;
	uint64_t alloc_size = size;
	if (size <= PVR_BO_POOL_MAX_SZ && fBoPoolCnt > 0) {
		int best_pi = -1;
		uint64_t best_sz = ~0ULL;
		for (uint32_t pi = 0; pi < fBoPoolCnt; pi++) {
			struct pvr_bo *pb = &fBuffers[fBoPoolIdx[pi]];
			uint64_t psz = pb->alloc_size ? pb->alloc_size : pb->size;
			if (pb->memory != NULL && pb->pooled && pb->flags == args->flags &&
			    psz >= size && psz <= (size * 4ULL) && psz < best_sz) {
				best_pi = (int)pi;
				best_sz = psz;
				if (best_sz == size) break;
			}
		}
		if (best_pi >= 0) {
			uint32_t idx = fBoPoolIdx[best_pi];
			slot = &fBuffers[idx];
			handle = idx + 1u;
			mem = OSDynamicCast(IOBufferMemoryDescriptor, slot->memory);
			alloc_size = slot->alloc_size ? slot->alloc_size : slot->size;
			fBoPoolBytes -= alloc_size;
			fBoPoolIdx[best_pi] = fBoPoolIdx[--fBoPoolCnt];
			slot->pooled = false;
			slot->evicting = false;
			slot->lru = 0;
			gBoHit++;
			if ((args->flags & (DRM_PVR_BO_BYPASS_DEVICE_CACHE | DRM_PVR_BO_PM_FW_PROTECT)) != 0) {
				uint64_t tz0 = pvr_now_us();
				void *v = mem ? mem->getBytesNoCopy() : NULL;
				if (v != NULL) bzero(v, (size_t)size);
				gBoZeroUs += (pvr_now_us() - tz0);
			}
		}
	}
	if (mem == NULL) {
		for (uint32_t n = 0; n < PVR_MAX_BUFFERS; n++) {
			uint32_t i = (fNextBuffer + n) % PVR_MAX_BUFFERS;
			if (fBuffers[i].memory == NULL) {
				slot = &fBuffers[i];
				handle = i + 1u;
				fNextBuffer = i + 1u;
				break;
			}
		}
		if (slot == NULL) {
			return kIOReturnNoResources;
		}
		gBoMiss++;
		mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
		    (vm_size_t)size, PAGE_SIZE);
		if (mem == NULL) {
			return kIOReturnNoMemory;
		}
		alloc_size = size;
	}
	slot->memory = mem;
	slot->surface = NULL;
	slot->size = size;
	slot->alloc_size = alloc_size;
	slot->flags = args->flags;
	slot->map_refs = 0;
	slot->lru = 0;
	slot->pooled = false;
	slot->evicting = false;
	args->handle = handle;
	OSIncrementAtomic((SInt32 *)&gPvrBuffers);
	return kIOReturnSuccess;
}

IOReturn
HakiosPVRUserClient::handleVmMap(struct drm_pvr_ioctl_vm_map_args *args)
{
	if (args->_padding_14 != 0 || args->flags != 0 || args->size == 0 ||
	    (args->device_addr & 0x3FFFULL) != 0 || (args->offset & 0x3FFFULL) != 0 ||
	    (args->size & 0x3FFFULL) != 0) {
		return kIOReturnBadArgument;
	}
	if (args->vm_context_handle == 0 || args->vm_context_handle > PVR_MAX_VM_CTXS) {
		return kIOReturnNotFound;
	}
	struct pvr_vm_slot *vs = &fVmSlots[args->vm_context_handle - 1u];
	struct pvr_bo *bo = getBO(args->handle);
	if (vs->vm == NULL || bo == NULL || args->offset + args->size > bo->size) {
		return kIOReturnBadArgument;
	}
	uint32_t npages = (uint32_t)(args->size >> 14);
	uint64_t *phys = IONewData(uint64_t, npages);
	if (phys == NULL) {
		return kIOReturnNoMemory;
	}
	bool ok = true;
	for (uint32_t i = 0; i < npages; i++) {
		IOByteCount len = 0;
		addr64_t pa = bo->memory->getPhysicalSegment(args->offset + (uint64_t)i * PAGE_SIZE,
		    &len, kIOMemoryMapperNone);
		if (pa == 0) {
			ok = false;
			break;
		}
		phys[i] = (uint64_t)pa;
	}
	if (ok) {
		bool pm_prot = (bo->flags & DRM_PVR_BO_PM_FW_PROTECT) != 0;
		bool slc_bypass = (bo->flags & DRM_PVR_BO_BYPASS_DEVICE_CACHE) != 0 || bo->surface != NULL;
		uint64_t tm0 = pvr_now_us();
		ok = mtk_pvr_vm_map_pages(vs->vm, args->device_addr, phys, npages, false, pm_prot, slc_bypass);
		gStatMapCnt++;
		gStatMapUs += (pvr_now_us() - tm0);
	}
	IODeleteData(phys, uint64_t, npages);
	if (!ok) {
		return kIOReturnError;
	}
	/* Record mapping in O(1) hash bucket so CREATE_FREE_LIST can find the BO */
	if (vs->maps != NULL) {
		int32_t idx = vs->map_free;
		if (idx >= 0) {
			vs->map_free = vs->maps[idx].next;
			uint32_t bkt = pvr_vm_bucket(args->device_addr);
			vs->maps[idx].device_addr = args->device_addr;
			vs->maps[idx].size = args->size;
			vs->maps[idx].bo_offset = args->offset;
			vs->maps[idx].bo_handle = args->handle;
			vs->maps[idx].used = true;
			vs->maps[idx].next = vs->map_head[bkt];
			vs->map_head[bkt] = idx;
			bo->map_refs++;
		} else {
			static bool gMapsFullLogged;
			if (!gMapsFullLogged) {
				gMapsFullLogged = true;
				hakios_keep("HakiosPVR: MAPS_FULL vm=%u h=%u va=%#llx sz=%#llx",
				    args->vm_context_handle, args->handle,
				    (unsigned long long)args->device_addr, (unsigned long long)args->size);
			}
		}
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosPVRUserClient::handleVmUnmap(struct drm_pvr_ioctl_vm_unmap_args *args)
{
	if (args->_padding_4 != 0 || args->size == 0 || (args->device_addr & 0x3FFFULL) != 0) {
		return kIOReturnBadArgument;
	}
	if (args->vm_context_handle == 0 || args->vm_context_handle > PVR_MAX_VM_CTXS) {
		return kIOReturnNotFound;
	}
	struct pvr_vm_slot *vs = &fVmSlots[args->vm_context_handle - 1u];
	if (vs->vm == NULL) {
		return kIOReturnNotFound;
	}
	mtk_pvr_vm_unmap(vs->vm, args->device_addr, args->size);
	if (vs->maps != NULL) {
		uint32_t bkt = pvr_vm_bucket(args->device_addr);
		int32_t *pp = &vs->map_head[bkt];
		while (*pp >= 0) {
			int32_t idx = *pp;
			if (vs->maps[idx].used && vs->maps[idx].device_addr == args->device_addr) {
				struct pvr_bo *ub = getBO(vs->maps[idx].bo_handle);
				if (ub != NULL && ub->map_refs > 0) ub->map_refs--;
				vs->maps[idx].used = false;
				*pp = vs->maps[idx].next;
				vs->maps[idx].next = vs->map_free;
				vs->map_free = idx;
			} else {
				pp = &vs->maps[idx].next;
			}
		}
	}
	return kIOReturnSuccess;
}

/* ---- FREE_LIST ---- */

IOReturn
HakiosPVRUserClient::handleCreateFreeList(struct drm_pvr_ioctl_create_free_list_args *args)
{
	if (args->grow_threshold > 100u ||
	    args->initial_num_pages > args->max_num_pages ||
	    args->grow_num_pages > args->max_num_pages ||
	    args->max_num_pages == 0 ||
	    (args->initial_num_pages < args->max_num_pages && args->grow_num_pages == 0) ||
	    (args->initial_num_pages == args->max_num_pages && args->grow_num_pages != 0) ||
	    (args->initial_num_pages & PVR_FREELIST_ALIGN_MASK) != 0 ||
	    (args->max_num_pages & PVR_FREELIST_ALIGN_MASK) != 0 ||
	    (args->grow_num_pages & PVR_FREELIST_ALIGN_MASK) != 0) {
		return kIOReturnBadArgument;
	}
	if (args->vm_context_handle == 0 || args->vm_context_handle > PVR_MAX_VM_CTXS) {
		return kIOReturnBadArgument;
	}
	struct pvr_vm_slot *vs = &fVmSlots[args->vm_context_handle - 1u];
	if (vs->vm == NULL || vs->maps == NULL) {
		return kIOReturnBadArgument;
	}
	/* Find the PM_FW_PROTECT BO mapped at free_list_gpu_addr (fast exact-start bucket check first) */
	struct pvr_bo *fl_bo = NULL;
	uint64_t bo_off = 0, map_sz = 0;
	uint32_t fl_bo_handle = 0;
	for (int32_t idx = vs->map_head[pvr_vm_bucket(args->free_list_gpu_addr)];
	    idx >= 0; idx = vs->maps[idx].next) {
		if (vs->maps[idx].used &&
		    vs->maps[idx].device_addr == args->free_list_gpu_addr) {
			fl_bo = getBO(vs->maps[idx].bo_handle);
			fl_bo_handle = vs->maps[idx].bo_handle;
			bo_off = vs->maps[idx].bo_offset;
			map_sz = vs->maps[idx].size;
			break;
		}
	}
	if (fl_bo == NULL) {
		for (uint32_t i = 0; i < PVR_MAX_VM_MAPS; i++) {
			if (vs->maps[i].used &&
			    args->free_list_gpu_addr >= vs->maps[i].device_addr &&
			    args->free_list_gpu_addr < vs->maps[i].device_addr + vs->maps[i].size) {
				fl_bo = getBO(vs->maps[i].bo_handle);
				fl_bo_handle = vs->maps[i].bo_handle;
				bo_off = vs->maps[i].bo_offset + (args->free_list_gpu_addr - vs->maps[i].device_addr);
				map_sz = vs->maps[i].size - (args->free_list_gpu_addr - vs->maps[i].device_addr);
				break;
			}
		}
	}
	if (fl_bo == NULL || fl_bo->surface != NULL ||
	    map_sz < (uint64_t)args->max_num_pages * sizeof(uint32_t)) {
		static uint32_t gFlFailLog;
		if (gFlFailLog++ < 4u) {
			hakios_keep("HakiosPVR: FL_FAIL gpu=%#llx bo=%p surf=%p map_sz=%llu need=%llu",
			    (unsigned long long)args->free_list_gpu_addr, fl_bo,
			    fl_bo ? fl_bo->surface : NULL, (unsigned long long)map_sz,
			    (unsigned long long)args->max_num_pages * sizeof(uint32_t));
		}
		return kIOReturnBadArgument;
	}
	uint32_t slot_idx = 0;
	for (uint32_t i = 0; i < PVR_MAX_FREELISTS; i++) {
		if (!fFreeLists[i].used) {
			slot_idx = i + 1u;
			break;
		}
	}
	if (slot_idx == 0) {
		return kIOReturnNoResources;
	}
	struct pvr_freelist_slot *fl = &fFreeLists[slot_idx - 1u];

	/* Global freelist safety floor: Mesa defaults to 2 MB (512 pages) expecting
	 * dynamic FWCCB_CMD_FREELIST_GROW, which causes repeated SPM parameter-buffer
	 * OOM partial renders (~120 ms GPU stalls) under heavy UI load.  Give any
	 * large growable freelist (max >= 4096 pages, i.e. the single global FL per
	 * device) 16 MB (4096 pages) upfront; tiny per-HWRT local freelists are untouched. */
	uint32_t init_pages = args->initial_num_pages;
	if (args->max_num_pages >= 4096u && init_pages < 4096u) {
		init_pages = 4096u;
	}

	/* Allocate physical backing memory for init_pages * 4 KB PM pages (or reuse pooled) */
	uint64_t pm_bytes = round_page_64((uint64_t)init_pages * PVR_PM_PAGE_SIZE);
	IOBufferMemoryDescriptor *pm_mem = NULL;
	bool fl_from_pool = false;
	for (uint32_t pi = 0; pi < fFlPoolCnt; pi++) {
		if (fFlPool[pi].pm_bytes == pm_bytes) {
			fl->fw_obj = fFlPool[pi].fw_obj;
			pm_mem = fFlPool[pi].pm_backing;
			fFlPool[pi] = fFlPool[--fFlPoolCnt];
			fl_from_pool = true;
			break;
		}
	}
	if (!fl_from_pool) {
		pm_mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMapWriteCombineCache, (vm_size_t)pm_bytes, PAGE_SIZE);
		if (pm_mem == NULL) {
			return kIOReturnNoMemory;
		}
		if (!mtk_pvr_fw_alloc_obj(&fl->fw_obj, sizeof(struct rogue_fwif_freelist))) {
			pm_mem->release();
			return kIOReturnNoMemory;
		}
	}

	/* Fill page_list entries (4 KB physical PFNs) into fl_bo starting at (max_pages - init_pages) */
	IOBufferMemoryDescriptor *fl_buf = OSDynamicCast(IOBufferMemoryDescriptor, fl_bo->memory);
	if (fl_buf == NULL) {
		mtk_pvr_fw_free_obj(&fl->fw_obj);
		pm_mem->release();
		return kIOReturnBadArgument;
	}
	uint32_t *page_list = (uint32_t *)((uint8_t *)fl_buf->getBytesNoCopy() + bo_off);
	uint32_t start_page = args->max_num_pages - init_pages;
	uint32_t entry_off = ((start_page * 4u) & ~(PVR_FREELIST_ALIGN_BYTES - 1u)) / 4u;
	uint32_t written = 0, pfn0 = 0, pfn_last = 0, bad_pfn = 0;
	IOByteCount fl_len = 0;
	uint64_t fl_pa0 = (uint64_t)fl_buf->getPhysicalSegment(bo_off, &fl_len, kIOMemoryMapperNone);
	for (uint64_t off = 0; off < pm_bytes && written < init_pages; off += PAGE_SIZE) {
		IOByteCount len = 0;
		addr64_t pa = pm_mem->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
		uint32_t pfn = (uint32_t)(pa >> PVR_PM_PAGE_SHIFT);
		if (pa == 0 || len < PAGE_SIZE || pfn < 0x40000u || pfn >= 0xC0000u) {
			bad_pfn++;
		}
		for (uint32_t sub = 0; sub < (PAGE_SIZE / PVR_PM_PAGE_SIZE) && written < init_pages; sub++) {
			uint32_t v = pfn + sub;
			if (written == 0) pfn0 = v;
			pfn_last = v;
			page_list[entry_off + written++] = v;
		}
	}
	mtk_pvr_fw_flush((vm_offset_t)page_list, (size_t)args->max_num_pages * sizeof(uint32_t));
	uint32_t rd0 = ((volatile uint32_t *)page_list)[entry_off];
	uint32_t rd_last = written ? ((volatile uint32_t *)page_list)[entry_off + written - 1u] : 0u;
	if (bad_pfn != 0 || rd0 != pfn0 || rd_last != pfn_last || fl_pa0 == 0) {
		hakios_keep("HakiosPVR: FL_BAD va=%#llx bo=%u off=%#llx fl_pa0=%#llx pfn=%#x/%#x rd=%#x/%#x bad=%u",
		    (unsigned long long)args->free_list_gpu_addr, fl_bo_handle,
		    (unsigned long long)bo_off, (unsigned long long)fl_pa0,
		    pfn0, pfn_last, rd0, rd_last, bad_pfn);
	}

	/* Calculate ready_pages (matching pvr_free_list.c) */
	uint32_t ready = (init_pages * args->grow_threshold) / 100u;
	if (ready > args->grow_num_pages) {
		ready = args->grow_num_pages;
	}
	ready &= ~PVR_FREELIST_ALIGN_MASK;

	fl->used = true;
	fl->fw_id = gNextFwId++;
	fl->initial_pages = init_pages;
	fl->max_pages = args->max_num_pages;
	fl->grow_pages = args->grow_num_pages;
	fl->grow_threshold = args->grow_threshold;
	fl->current_pages = init_pages - ready;
	fl->ready_pages = ready;
	fl->fl_bo_handle = fl_bo_handle;
	fl->entry_off = entry_off;
	fl->bo_off = bo_off;
	fl->gpu_addr = args->free_list_gpu_addr;
	fl->pm_backing = pm_mem;
	fl->pm_bytes = pm_bytes;

	struct rogue_fwif_freelist *fw = (struct rogue_fwif_freelist *)fl->fw_obj.va;
	bzero(fw, sizeof(*fw));
	fw->max_pages = fl->max_pages;
	fw->current_pages = fl->current_pages;
	fw->grow_pages = fl->grow_pages;
	fw->ready_pages = fl->ready_pages;
	fw->freelist_id = fl->fw_id;
	fw->grow_pending = 0;
	fw->current_stack_top = fl->current_pages - 1u;
	fw->freelist_dev_addr = fl->gpu_addr;
	fw->current_dev_addr = (fl->gpu_addr +
	    (uint64_t)(fl->max_pages - fl->current_pages) * sizeof(uint32_t)) &
	    ~((uint64_t)PVR_FREELIST_ALIGN_BYTES - 1ULL);
	mtk_pvr_fw_flush(fl->fw_obj.va, sizeof(*fw));

	fFlCreates++;
	args->handle = slot_idx;
	{
		struct pvr_fl_rec *rec = &gLastFL[gLastFLIdx++ & 7u];
		rec->id = fl->fw_id; rec->init = fl->initial_pages; rec->max = fl->max_pages;
		rec->grow = fl->grow_pages; rec->ready = fl->ready_pages; rec->cur = fl->current_pages;
		rec->fw_addr = fl->fw_obj.fw_addr;
		rec->bo_h = fl_bo_handle; rec->bo_off = bo_off; rec->gpu_addr = args->free_list_gpu_addr;
		rec->fl_pa0 = fl_pa0; rec->pfn0 = pfn0; rec->pfn_last = pfn_last;
		rec->rd0 = rd0; rec->rd_last = rd_last; rec->bad_pfn = bad_pfn;
	}
	if (gPvrStats && fl->max_pages >= 64u) {
		hakios_keep("HakiosPVR: FL[%u] id=%u init=%u max=%u grow=%u ready=%u cur=%u",
		    slot_idx, fl->fw_id, fl->initial_pages, fl->max_pages,
		    fl->grow_pages, fl->ready_pages, fl->current_pages);
	}
	return kIOReturnSuccess;
}

/* ---- HWRT_DATASET ---- */

static uint64_t
pvr_multisamplectl(uint32_t samples, bool y_flip)
{
	static const uint8_t sx[4][8] = {
		{ 8 }, { 12, 4 }, { 6, 14, 2, 10 }, { 9, 7, 13, 5, 3, 1, 11, 15 }
	};
	static const uint8_t sy[4][8] = {
		{ 8 }, { 12, 4 }, { 2, 6, 10, 14 }, { 5, 11, 9, 3, 13, 7, 15, 1 }
	};
	uint32_t idx = (samples >= 8) ? 3u : (samples >= 4) ? 2u : (samples >= 2) ? 1u : 0u;
	uint64_t val = 0;
	for (uint32_t i = 0; i < 8u; i++) {
		val |= (uint64_t)sx[idx][i] << (i * 8u);
		uint64_t y = y_flip ? ((16u - sy[idx][i]) & 0xfu) : sy[idx][i];
		val |= y << (i * 8u + 4u);
	}
	return val;
}

IOReturn
HakiosPVRUserClient::handleCreateHwrt(struct drm_pvr_ioctl_create_hwrt_dataset_args *args)
{
	if (args->width == 0 || args->height == 0 || args->samples == 0 || args->layers == 0) {
		return kIOReturnBadArgument;
	}
	struct pvr_freelist_slot *fl[2];
	for (int i = 0; i < 2; i++) {
		uint32_t h = args->free_list_handles[i];
		if (h == 0 || h > PVR_MAX_FREELISTS || !fFreeLists[h - 1u].used) {
			return kIOReturnBadArgument;
		}
		fl[i] = &fFreeLists[h - 1u];
	}
	uint32_t slot_idx = 0;
	for (uint32_t i = 0; i < PVR_MAX_HWRTS; i++) {
		if (!fHwrts[i].used) {
			slot_idx = i + 1u;
			break;
		}
	}
	if (slot_idx == 0) {
		return kIOReturnNoResources;
	}
	struct pvr_hwrt_slot *hw = &fHwrts[slot_idx - 1u];
	bzero(hw, sizeof(*hw));
	hw->width = args->width;
	hw->height = args->height;
	hw->samples = args->samples;
	hw->layers = args->layers;
	hw->fl_handles[0] = args->free_list_handles[0];
	hw->fl_handles[1] = args->free_list_handles[1];

	bool hwrt_from_pool = false;
	if (args->layers == 1u && fHwrtPoolCnt > 0) {
		struct pvr_hwrt_pool_ent *e = &fHwrtPool[--fHwrtPoolCnt];
		hw->common_fw = e->common_fw;
		hw->rt_fw[0] = e->rt_fw[0];
		hw->rt_fw[1] = e->rt_fw[1];
		hwrt_from_pool = true;
	} else if (!mtk_pvr_fw_alloc_obj(&hw->common_fw, sizeof(struct rogue_fwif_hwrtdata_common))) {
		return kIOReturnNoMemory;
	}

	/* GE8320 (Series 8XE, SPF v1, tile_size 16x16, isp_samples_per_pixel=1) */
	uint32_t num_tiles_x = (args->width + 15u) / 16u;
	uint32_t num_tiles_y = (args->height + 15u) / 16u;
	uint32_t mtile_x0 = num_tiles_x;
	uint32_t mtile_y0 = num_tiles_y;
	uint32_t tile_max_x = num_tiles_x - 1u;
	uint32_t tile_max_y = num_tiles_y - 1u;
	uint32_t isp_mx = mtile_x0 << (args->samples >= 4u ? 1u : 0u);
	uint32_t isp_my = mtile_y0 << (args->samples >= 2u ? 1u : 0u);
	uint32_t teaa = (args->samples >= 2u ? 0x4u : 0u) | (args->samples >= 4u ? 0x2u : 0u);

	struct rogue_fwif_hwrtdata_common *cmn = (struct rogue_fwif_hwrtdata_common *)hw->common_fw.va;
	bzero(cmn, sizeof(*cmn));
	cmn->geom_caches_need_zeroing = 0;
	cmn->screen_pixel_max = ((args->width - 1u) & 0x7fffu) | (((args->height - 1u) & 0x7fffu) << 16);
	cmn->multi_sample_ctl = pvr_multisamplectl(args->samples, false);
	cmn->flipped_multi_sample_ctl = pvr_multisamplectl(args->samples, true);
	cmn->tpc_stride = args->geom_data_args.tpc_stride;
	cmn->tpc_size = args->geom_data_args.tpc_size;
	cmn->te_screen = (tile_max_x & 0x1ffu) | ((tile_max_y & 0x1ffu) << 12);
	cmn->mtile_stride = mtile_x0 * mtile_y0;
	cmn->teaa = teaa;
	cmn->te_mtile1 = (mtile_x0 & 0x1ffu) << 18;
	cmn->te_mtile2 = (mtile_y0 & 0x1ffu) << 18;
	cmn->isp_merge_lower_x = args->isp_merge_lower_x;
	cmn->isp_merge_lower_y = args->isp_merge_lower_y;
	cmn->isp_merge_upper_x = args->isp_merge_upper_x;
	cmn->isp_merge_upper_y = args->isp_merge_upper_y;
	cmn->isp_merge_scale_x = args->isp_merge_scale_x;
	cmn->isp_merge_scale_y = args->isp_merge_scale_y;
	cmn->rgn_header_size = args->region_header_size;
	cmn->isp_mtile_size = ((isp_mx & 0x3ffu) << 16) | (isp_my & 0x3ffu);
	mtk_pvr_fw_flush(hw->common_fw.va, sizeof(*cmn));

	for (int i = 0; i < 2; i++) {
		if (!hwrt_from_pool && !mtk_pvr_fw_alloc_obj(&hw->rt_fw[i], sizeof(struct rogue_fwif_hwrtdata))) {
			hw->used = true;
			destroyHwrtSlot(hw);
			return kIOReturnNoMemory;
		}
		struct rogue_fwif_hwrtdata *rt = (struct rogue_fwif_hwrtdata *)hw->rt_fw[i].va;
		bzero(rt, sizeof(*rt));
		rt->hwrt_data_common_fw_addr = hw->common_fw.fw_addr;
		rt->freelists_fw_addr[0] = fl[0]->fw_obj.fw_addr;
		rt->freelists_fw_addr[1] = fl[1]->fw_obj.fw_addr;
		rt->tail_ptrs_dev_addr = args->geom_data_args.tpc_dev_addr;
		rt->vheap_table_dev_addr = args->geom_data_args.vheap_table_dev_addr;
		rt->rtc_dev_addr = args->geom_data_args.rtc_dev_addr;
		rt->pm_mlist_dev_addr = args->rt_data_args[i].pm_mlist_dev_addr;
		rt->macrotile_array_dev_addr = args->rt_data_args[i].macrotile_array_dev_addr;
		rt->rgn_header_dev_addr = args->rt_data_args[i].region_header_dev_addr;
		rt->rta_ctl.max_rts = args->layers;
		if (args->layers > 1u) {
			if (!mtk_pvr_fw_alloc_obj(&hw->srtc_fw[i], args->layers * 4u) ||
			    !mtk_pvr_fw_alloc_obj(&hw->raa_fw[i], args->layers * 4u)) {
				hw->used = true;
				destroyHwrtSlot(hw);
				return kIOReturnNoMemory;
			}
			rt->rta_ctl.valid_render_targets_fw_addr = hw->srtc_fw[i].fw_addr;
			rt->rta_ctl.rta_num_partial_renders_fw_addr = hw->raa_fw[i].fw_addr;
		}
		mtk_pvr_fw_flush(hw->rt_fw[i].va, sizeof(*rt));
	}
	hw->used = true;
	fHwrtCreates++;
	args->handle = slot_idx;
	{
		uint32_t live = (fHwrtCreates >= fHwrtDestroys) ? (fHwrtCreates - fHwrtDestroys) : 0u;
		if (live >= fHwrtHighWater + 64u) {
			fHwrtHighWater = live;
			logPoolState("hwm");
		}
	}
	return kIOReturnSuccess;
}

/* ---- CONTEXT ---- */

bool
HakiosPVRUserClient::initQueueSlot(struct pvr_queue_slot *q, uint32_t job_type, uint32_t ctx_offset,
    uint32_t fw_mem_ctx_addr, uint32_t priority, uint32_t ctx_id,
    uint64_t callstack_addr, struct rogue_fwif_fwcommoncontext *cctx)
{
	uint32_t state_sz = (job_type == DRM_PVR_JOB_TYPE_GEOMETRY) ? sizeof(struct rogue_fwif_geom_ctx_state) :
	    (job_type == DRM_PVR_JOB_TYPE_COMPUTE) ? sizeof(struct rogue_fwif_compute_ctx_state) :
	    sizeof(struct rogue_fwif_frag_ctx_state);

	if (!mtk_pvr_fw_alloc_obj(&q->cccb_ctl, sizeof(struct rogue_fwif_cccb_ctl)) ||
	    !mtk_pvr_fw_alloc_obj(&q->cccb, PVR_CCCB_SIZE) ||
	    !mtk_pvr_fw_alloc_obj(&q->reg_state, state_sz) ||
	    !mtk_pvr_fw_alloc_obj(&q->timeline_ufo, 64u)) {
		destroyQueueSlot(q, 0);
		return false;
	}
	struct rogue_fwif_cccb_ctl *ctl = (struct rogue_fwif_cccb_ctl *)q->cccb_ctl.va;
	bzero(ctl, sizeof(*ctl));
	ctl->wrap_mask = PVR_CCCB_SIZE - 1u;
	mtk_pvr_fw_flush(q->cccb_ctl.va, sizeof(*ctl));

	if (job_type == DRM_PVR_JOB_TYPE_GEOMETRY) {
		struct rogue_fwif_geom_ctx_state *gs = (struct rogue_fwif_geom_ctx_state *)q->reg_state.va;
		gs->geom_core[0].geom_reg_vdm_call_stack_pointer_init = callstack_addr;
		mtk_pvr_fw_flush(q->reg_state.va, sizeof(*gs));
	}

	q->used = true;
	q->job_type = job_type;
	q->ctx_offset = ctx_offset;
	q->woff = 0;
	q->seqno = 0;

	bzero(cctx, sizeof(*cctx));
	cctx->ccbctl_fw_addr = q->cccb_ctl.fw_addr;
	cctx->ccb_fw_addr = q->cccb.fw_addr;
	cctx->context_state_addr = q->reg_state.fw_addr;
	cctx->dm = (job_type == DRM_PVR_JOB_TYPE_GEOMETRY) ? PVR_FWIF_DM_GEOM :
	    (job_type == DRM_PVR_JOB_TYPE_COMPUTE) ? PVR_FWIF_DM_CDM : PVR_FWIF_DM_FRAG;
	cctx->priority = priority;
	cctx->max_deadline_ms = 30000u;
	cctx->fw_mem_context_fw_addr = fw_mem_ctx_addr;
	cctx->server_common_context_id = ctx_id;
	cctx->pid = (uint32_t)proc_selfpid();
	return true;
}

IOReturn
HakiosPVRUserClient::handleCreateContext(struct drm_pvr_ioctl_create_context_args *args)
{
	if (args->flags != 0 || args->vm_context_handle == 0 || args->vm_context_handle > PVR_MAX_VM_CTXS) {
		return kIOReturnBadArgument;
	}
	struct pvr_vm_slot *vs = &fVmSlots[args->vm_context_handle - 1u];
	if (vs->vm == NULL) {
		return kIOReturnBadArgument;
	}
	uint32_t prio = (args->priority < 0) ? 0u : (args->priority > 0) ? 2u : 1u;
	uint32_t fw_sz = 0;
	if (args->type == DRM_PVR_CTX_TYPE_RENDER) {
		fw_sz = sizeof(struct rogue_fwif_fwrendercontext);
	} else if (args->type == DRM_PVR_CTX_TYPE_COMPUTE) {
		fw_sz = sizeof(struct rogue_fwif_fwcomputecontext);
	} else if (args->type == DRM_PVR_CTX_TYPE_TRANSFER_FRAG) {
		fw_sz = sizeof(struct rogue_fwif_fwtransfercontext);
	} else {
		return kIOReturnBadArgument;
	}

	uint32_t slot_idx = 0;
	for (uint32_t i = 0; i < PVR_MAX_CONTEXTS; i++) {
		if (!fCtxs[i].used) {
			slot_idx = i + 1u;
			break;
		}
	}
	if (slot_idx == 0) {
		return kIOReturnNoResources;
	}
	struct pvr_ctx_slot *ctx = &fCtxs[slot_idx - 1u];
	bzero(ctx, sizeof(*ctx));
	ctx->type = args->type;
	ctx->ctx_id = gNextFwId++;
	ctx->vm_handle = args->vm_context_handle;

	if (!mtk_pvr_fw_alloc_obj(&ctx->fw_ctx, fw_sz)) {
		return kIOReturnNoMemory;
	}
	uint32_t fw_mem_ctx = mtk_pvr_vm_fw_mem_ctx_addr(vs->vm);

	/* Copy optional static_context_state from userspace */
	uint8_t *state_buf = NULL;
	if (args->static_context_state_len > 0) {
		if (args->static_context_state_len > 4096u || args->static_context_state == 0) {
			mtk_pvr_fw_free_obj(&ctx->fw_ctx);
			return kIOReturnBadArgument;
		}
		state_buf = (uint8_t *)IOMallocData(args->static_context_state_len);
		if (state_buf == NULL ||
		    copyin((user_addr_t)args->static_context_state, state_buf, args->static_context_state_len) != 0) {
			if (state_buf) IOFreeData(state_buf, args->static_context_state_len);
			mtk_pvr_fw_free_obj(&ctx->fw_ctx);
			return kIOReturnVMError;
		}
	}

	bool ok = false;
	if (args->type == DRM_PVR_CTX_TYPE_RENDER) {
		struct rogue_fwif_fwrendercontext *rc = (struct rogue_fwif_fwrendercontext *)ctx->fw_ctx.va;
		ok = state_buf != NULL &&
		    initQueueSlot(&ctx->q[0], DRM_PVR_JOB_TYPE_GEOMETRY,
		        (uint32_t)offsetof(struct rogue_fwif_fwrendercontext, geom_context),
		        fw_mem_ctx, prio, ctx->ctx_id, args->callstack_addr, &rc->geom_context) &&
		    initQueueSlot(&ctx->q[1], DRM_PVR_JOB_TYPE_FRAGMENT,
		        (uint32_t)offsetof(struct rogue_fwif_fwrendercontext, frag_context),
		        fw_mem_ctx, prio, ctx->ctx_id, 0, &rc->frag_context) &&
		    pvr_stream_parse(state_buf, args->static_context_state_len,
		        kStaticRenderStream, (uint32_t)(sizeof(kStaticRenderStream) / sizeof(kStaticRenderStream[0])),
		        0, 0, (uint8_t *)&rc->static_render_context_state.ctxswitch_regs[0],
		        sizeof(rc->static_render_context_state.ctxswitch_regs[0]));
	} else if (args->type == DRM_PVR_CTX_TYPE_COMPUTE) {
		struct rogue_fwif_fwcomputecontext *cc = (struct rogue_fwif_fwcomputecontext *)ctx->fw_ctx.va;
		ok = state_buf != NULL &&
		    initQueueSlot(&ctx->q[0], DRM_PVR_JOB_TYPE_COMPUTE,
		        (uint32_t)offsetof(struct rogue_fwif_fwcomputecontext, cdm_context),
		        fw_mem_ctx, prio, ctx->ctx_id, 0, &cc->cdm_context) &&
		    pvr_stream_parse(state_buf, args->static_context_state_len,
		        kStaticComputeStream, (uint32_t)(sizeof(kStaticComputeStream) / sizeof(kStaticComputeStream[0])),
		        0, 0, (uint8_t *)&cc->static_compute_context_state.ctxswitch_regs,
		        sizeof(cc->static_compute_context_state.ctxswitch_regs));
	} else {
		struct rogue_fwif_fwtransfercontext *tc = (struct rogue_fwif_fwtransfercontext *)ctx->fw_ctx.va;
		ok = args->static_context_state_len == 0 &&
		    initQueueSlot(&ctx->q[0], DRM_PVR_JOB_TYPE_TRANSFER_FRAG,
		        (uint32_t)offsetof(struct rogue_fwif_fwtransfercontext, tq_context),
		        fw_mem_ctx, prio, ctx->ctx_id, 0, &tc->tq_context);
	}
	if (state_buf != NULL) {
		IOFreeData(state_buf, args->static_context_state_len);
	}
	if (!ok) {
		ctx->used = true;
		destroyCtxSlot(ctx);
		return kIOReturnBadArgument;
	}
	mtk_pvr_fw_flush(ctx->fw_ctx.va, fw_sz);
	ctx->used = true;
	args->handle = slot_idx;
	return kIOReturnSuccess;
}

/* ---- SUBMIT_JOBS ---- */

static uint32_t
conv_geom_flags(uint32_t f)
{
	uint32_t o = 0;
	if (f & (1u << 0)) o |= (1u << 0); /* FIRST */
	if (f & (1u << 1)) o |= (1u << 1); /* LAST */
	if (f & (1u << 2)) o |= (1u << 3); /* SINGLE_CORE */
	return o;
}

static uint32_t
conv_frag_flags(uint32_t f)
{
	uint32_t o = 0;
	if (f & (1u << 0)) o |= (1u << 3);  /* SINGLE_CORE */
	if (f & (1u << 1)) o |= (1u << 7);  /* DEPTHBUFFER */
	if (f & (1u << 2)) o |= (1u << 8);  /* STENCILBUFFER */
	if (f & (1u << 3)) o |= (1u << 26); /* PREVENT_CDM_OVERLAP */
	if (f & (1u << 4)) o |= (1u << 19); /* SCRATCHBUFFER */
	if (f & (1u << 5)) o |= (1u << 5);  /* GET_VIS_RESULTS */
	if (f & (1u << 7)) o |= (1u << 15); /* DISABLE_PIXELMERGE */
	return o;
}

static bool
pvr_dump_gpu_va(struct pvr_vm_slot *vs, struct pvr_bo *bufs, const char *tag, uint64_t va, uint32_t ndw,
    uint32_t *out_dw = NULL, uint32_t out_max = 0)
{
	if (vs == NULL || vs->maps == NULL || bufs == NULL || ndw == 0) {
		return false;
	}
	uint64_t pte = vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, va) : 0ULL;
	uint64_t bytes = (uint64_t)ndw * 4ULL;
	for (uint32_t m = 0; m < PVR_MAX_VM_MAPS; m++) {
		if (vs->maps[m].used &&
		    va >= vs->maps[m].device_addr &&
		    va + bytes <= vs->maps[m].device_addr + vs->maps[m].size) {
			uint32_t bh = vs->maps[m].bo_handle;
			IOBufferMemoryDescriptor *vb = (bh > 0 && bh <= PVR_MAX_BUFFERS &&
			    bufs[bh - 1u].memory != NULL && !bufs[bh - 1u].pooled && !bufs[bh - 1u].evicting) ?
			    OSDynamicCast(IOBufferMemoryDescriptor, bufs[bh - 1u].memory) : NULL;
			if (vb == NULL) {
				hakios_keep("HakiosPVR: %s va=%#llx pte=%#llx bo=%u (no buf)",
				    tag, (unsigned long long)va, (unsigned long long)pte, bh);
				return false;
			}
			uint64_t off = vs->maps[m].bo_offset + (va - vs->maps[m].device_addr);
			uint32_t *dw = (uint32_t *)((uint8_t *)vb->getBytesNoCopy() + off);
			if (out_dw != NULL && out_max > 0) {
				uint32_t cp = ndw < out_max ? ndw : out_max;
				memcpy(out_dw, dw, (size_t)cp * 4u);
			}
			hakios_keep("HakiosPVR: %s va=%#llx pte=%#llx bo=%u off=%#llx",
			    tag, (unsigned long long)va, (unsigned long long)pte, bh, (unsigned long long)off);
			for (uint32_t k = 0; k < ndw; k += 8u) {
				uint32_t rem = ndw - k;
				hakios_keep("HakiosPVR: %s[%u] %#x %#x %#x %#x %#x %#x %#x %#x", tag, k,
				    rem > 0 ? dw[k + 0] : 0u, rem > 1 ? dw[k + 1] : 0u,
				    rem > 2 ? dw[k + 2] : 0u, rem > 3 ? dw[k + 3] : 0u,
				    rem > 4 ? dw[k + 4] : 0u, rem > 5 ? dw[k + 5] : 0u,
				    rem > 6 ? dw[k + 6] : 0u, rem > 7 ? dw[k + 7] : 0u);
			}
			return true;
		}
	}
	hakios_keep("HakiosPVR: %s va=%#llx pte=%#llx (unmapped in maps)",
	    tag, (unsigned long long)va, (unsigned long long)pte);
	return false;
}

static void
fill_kick_data(struct rogue_fwif_kccb_cmd_kick_data *k, struct pvr_queue_slot *q,
    uint32_t fw_ctx_addr, uint32_t hwrt_fw_addr)
{
	bzero(k, sizeof(*k));
	k->context_fw_addr = fw_ctx_addr + q->ctx_offset;
	k->client_woff_update = q->woff;
	k->client_wrap_mask_update = PVR_CCCB_SIZE - 1u;
	if (hwrt_fw_addr != 0) {
		k->cleanup_ctl_fw_addr[0] = hwrt_fw_addr + (uint32_t)offsetof(struct rogue_fwif_hwrtdata, cleanup_state);
		k->num_cleanup_ctl = 1u;
	}
}

void
HakiosPVRUserClient::reconstructPendingFreeLists(void)
{
	uint32_t ids[18];
	uint32_t cnt = mtk_pvr_take_fl_recon(ids, 18u);
	if (cnt == 0) {
		return;
	}
	for (uint32_t n = 0; n < cnt; n++) {
		struct pvr_freelist_slot *fl = NULL;
		for (uint32_t i = 0; i < PVR_MAX_FREELISTS; i++) {
			if (fFreeLists[i].used && fFreeLists[i].fw_id == ids[n]) {
				fl = &fFreeLists[i];
				break;
			}
		}
		if (fl == NULL) {
			continue;
		}
		struct pvr_bo *fl_bo = getBO(fl->fl_bo_handle);
		IOBufferMemoryDescriptor *fl_buf = fl_bo ? OSDynamicCast(IOBufferMemoryDescriptor, fl_bo->memory) : NULL;
		if (fl_buf != NULL && fl->pm_backing != NULL) {
			uint32_t *page_list = (uint32_t *)((uint8_t *)fl_buf->getBytesNoCopy() + fl->bo_off);
			uint64_t pm_bytes = round_page_64((uint64_t)fl->initial_pages * PVR_PM_PAGE_SIZE);
			uint32_t written = 0;
			for (uint64_t off = 0; off < pm_bytes && written < fl->initial_pages; off += PAGE_SIZE) {
				IOByteCount len = 0;
				addr64_t pa = fl->pm_backing->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
				uint32_t pfn = (uint32_t)(pa >> PVR_PM_PAGE_SHIFT);
				for (uint32_t sub = 0; sub < (PAGE_SIZE / PVR_PM_PAGE_SIZE) && written < fl->initial_pages; sub++) {
					page_list[fl->entry_off + written++] = pfn + sub;
				}
			}
			mtk_pvr_fw_flush((vm_offset_t)page_list, (size_t)fl->max_pages * sizeof(uint32_t));
		}
		struct rogue_fwif_freelist *fw = (struct rogue_fwif_freelist *)fl->fw_obj.va;
		if (fw != NULL) {
			fw->current_pages = fl->current_pages;
			fw->current_stack_top = fl->current_pages - 1u;
			fw->allocated_page_count = 0u;
			fw->allocated_mmu_page_count = 0u;
			mtk_pvr_fw_flush(fl->fw_obj.va, sizeof(*fw));
		}
		for (uint32_t h = 0; h < PVR_MAX_HWRTS; h++) {
			struct pvr_hwrt_slot *hw = &fHwrts[h];
			if (!hw->used) {
				continue;
			}
			for (int j = 0; j < 2; j++) {
				struct rogue_fwif_hwrtdata *rt = (struct rogue_fwif_hwrtdata *)hw->rt_fw[j].va;
				if (rt != NULL && (rt->freelists_fw_addr[0] == fl->fw_obj.fw_addr ||
				    rt->freelists_fw_addr[1] == fl->fw_obj.fw_addr)) {
					rt->state = 9u; /* ROGUE_FWIF_RTDATA_STATE_HWR */
					rt->hwrt_data_flags &= ~(1u << 2); /* ~HWRTDATA_HAS_LAST_GEOM */
					mtk_pvr_fw_flush(hw->rt_fw[j].va, sizeof(*rt));
				}
			}
		}
	}
	uint8_t kcmd[PVR_CCB_CMD_SIZE];
	bzero(kcmd, sizeof(kcmd));
	*(uint32_t *)(kcmd + 0) = PVR_KCCB_CMD_FREELIST_RECON_UPD;
	*(uint32_t *)(kcmd + 8) = cnt;
	memcpy(kcmd + 12, ids, cnt * sizeof(uint32_t));
	uint32_t kslot = 0;
	bool ok = mtk_pvr_kccb_send_async(kcmd, &kslot);
	hakios_keep("HakiosPVR: FL_RECON_UPD cnt=%u ids=%u/%u/%u ok=%d slot=%u",
	    cnt, ids[0], cnt > 1 ? ids[1] : 0u, cnt > 2 ? ids[2] : 0u, ok ? 1 : 0, kslot);
}

IOReturn
HakiosPVRUserClient::handleSubmitJobs(struct drm_pvr_ioctl_submit_jobs_args *args)
{
	uint64_t t_enter = pvr_now_us();
	reconstructPendingFreeLists();
	uint64_t t_m0 = pvr_now_us();
	(void)mtk_pvr_mmu_flush_if_dirty();
	uint64_t t_m1 = pvr_now_us();
	if (t_m1 - t_m0 > 5u) {
		gStatMmuCnt++;
		gStatMmuUs += (t_m1 - t_m0);
	}
	/* Invalidate 64 KB SLC asynchronously before this submit batch so CPU WC
	 * writes to reused VDM/PDS/VBO/UBO/staging BOs are always visible to GPU. */
	(void)mtk_pvr_slc_flush_inval(false);
	uint32_t count = args->jobs.count;
	if (count == 0 || count > 64u || args->jobs.array == 0) {
		return kIOReturnBadArgument;
	}
	uint32_t stride = args->jobs.stride ? args->jobs.stride : sizeof(struct drm_pvr_job);
	struct drm_pvr_job *jobs = IONewZero(struct drm_pvr_job, count);
	if (jobs == NULL) {
		return kIOReturnNoMemory;
	}
	size_t cp = stride < sizeof(struct drm_pvr_job) ? stride : sizeof(struct drm_pvr_job);
	for (uint32_t i = 0; i < count; i++) {
		if (copyin((user_addr_t)(args->jobs.array + (uint64_t)i * stride), &jobs[i], cp) != 0) {
			IODelete(jobs, struct drm_pvr_job, count);
			return kIOReturnVMError;
		}
	}

	IOReturn ret = kIOReturnSuccess;
	for (uint32_t i = 0; i < count && ret == kIOReturnSuccess; i++) {
		struct drm_pvr_job *j = &jobs[i];
		if (j->context_handle == 0 || j->context_handle > PVR_MAX_CONTEXTS ||
		    !fCtxs[j->context_handle - 1u].used || j->cmd_stream == 0 ||
		    j->cmd_stream_len == 0 || j->cmd_stream_len > 4096u) {
			ret = kIOReturnBadArgument;
			break;
		}
		struct pvr_ctx_slot *ctx = &fCtxs[j->context_handle - 1u];

		/* Pair GEOM + FRAG (including FRAG_PR for SPM/PR) via KCCB_CMD_COMBINED_GEOM_FRAG (117). */
		bool paired = (j->type == DRM_PVR_JOB_TYPE_GEOMETRY &&
		    i + 1u < count &&
		    jobs[i + 1u].type == DRM_PVR_JOB_TYPE_FRAGMENT &&
		    jobs[i + 1u].context_handle == j->context_handle &&
		    jobs[i + 1u].hwrt.set_handle == j->hwrt.set_handle &&
		    jobs[i + 1u].hwrt.data_index == j->hwrt.data_index);
		if (!paired && j->type == DRM_PVR_JOB_TYPE_FRAGMENT && (j->flags & (1u << 6)) != 0) {
			continue;
		}

		if (paired) {
			struct drm_pvr_job *jf = &jobs[i + 1u];
			bool frag_is_pr = (jf->flags & (1u << 6)) != 0;
			bool tripled = (frag_is_pr &&
			    i + 2u < count &&
			    jobs[i + 2u].type == DRM_PVR_JOB_TYPE_FRAGMENT &&
			    (jobs[i + 2u].flags & (1u << 6)) == 0 &&
			    jobs[i + 2u].context_handle == j->context_handle &&
			    jobs[i + 2u].hwrt.set_handle == j->hwrt.set_handle &&
			    jobs[i + 2u].hwrt.data_index == j->hwrt.data_index);
			struct drm_pvr_job *jf2 = tripled ? &jobs[i + 2u] : NULL;
			if (ctx->type != DRM_PVR_CTX_TYPE_RENDER ||
			    j->hwrt.set_handle == 0 || j->hwrt.set_handle > PVR_MAX_HWRTS ||
			    !fHwrts[j->hwrt.set_handle - 1u].used || j->hwrt.data_index >= 2u ||
			    jf->cmd_stream == 0 || jf->cmd_stream_len == 0 || jf->cmd_stream_len > 4096u ||
			    (tripled && (jf2->cmd_stream == 0 || jf2->cmd_stream_len == 0 || jf2->cmd_stream_len > 4096u))) {
				ret = kIOReturnBadArgument;
				break;
			}
			uint32_t hwrt_fw = fHwrts[j->hwrt.set_handle - 1u].rt_fw[j->hwrt.data_index].fw_addr;
			uint8_t *gs = (uint8_t *)IOMallocData(j->cmd_stream_len);
			uint8_t *fs = (uint8_t *)IOMallocData(jf->cmd_stream_len);
			uint8_t *fs2 = tripled ? (uint8_t *)IOMallocData(jf2->cmd_stream_len) : NULL;
			if (!gs || !fs || (tripled && !fs2) ||
			    copyin((user_addr_t)j->cmd_stream, gs, j->cmd_stream_len) != 0 ||
			    copyin((user_addr_t)jf->cmd_stream, fs, jf->cmd_stream_len) != 0 ||
			    (tripled && copyin((user_addr_t)jf2->cmd_stream, fs2, jf2->cmd_stream_len) != 0)) {
				if (gs) IOFreeData(gs, j->cmd_stream_len);
				if (fs) IOFreeData(fs, jf->cmd_stream_len);
				if (fs2) IOFreeData(fs2, jf2->cmd_stream_len);
				ret = kIOReturnVMError;
				break;
			}
			struct rogue_fwif_cmd_geom gcmd;
			struct rogue_fwif_cmd_frag fcmd, fcmd2;
			bzero(&gcmd, sizeof(gcmd));
			bzero(&fcmd, sizeof(fcmd));
			if (tripled) bzero(&fcmd2, sizeof(fcmd2));
			bool ok = pvr_stream_parse(gs, j->cmd_stream_len, kGeomStream,
			        (uint32_t)(sizeof(kGeomStream) / sizeof(kGeomStream[0])),
			        1u << 0, (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.tpu),
			        (uint8_t *)&gcmd, sizeof(gcmd)) &&
			    pvr_stream_parse(fs, jf->cmd_stream_len, kFragStream,
			        (uint32_t)(sizeof(kFragStream) / sizeof(kFragStream[0])),
			        1u << 1, (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.tpu),
			        (uint8_t *)&fcmd, sizeof(fcmd)) &&
			    (!tripled || pvr_stream_parse(fs2, jf2->cmd_stream_len, kFragStream,
			        (uint32_t)(sizeof(kFragStream) / sizeof(kFragStream[0])),
			        1u << 1, (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.tpu),
			        (uint8_t *)&fcmd2, sizeof(fcmd2)));
			IOFreeData(gs, j->cmd_stream_len);
			IOFreeData(fs, jf->cmd_stream_len);
			if (fs2) IOFreeData(fs2, jf2->cmd_stream_len);
			if (!ok) {
				ret = kIOReturnBadArgument;
				break;
			}
			struct pvr_queue_slot *gq = &ctx->q[0];
			struct pvr_queue_slot *fq = &ctx->q[1];
			struct pvr_hwrt_slot *hw = &fHwrts[j->hwrt.set_handle - 1u];
			uint32_t di = j->hwrt.data_index;
			bool need_same_fq_hw_fence = false;
			uint32_t hw_fseq = 0;
			if (hw->last_fq[di] != NULL) {
				volatile uint32_t *lu = (volatile uint32_t *)hw->last_fq[di]->timeline_ufo.va;
				__asm__ volatile("dmb ld" ::: "memory");
				uint32_t lcur = *lu;
				hw->last_fq[di]->done_seq = lcur;
				if ((int32_t)(lcur - hw->last_fseq[di]) < 0 && hw->last_fq[di] == fq) {
					need_same_fq_hw_fence = true;
					hw_fseq = hw->last_fseq[di];
				}
			}
			{
				volatile uint32_t *fu = (volatile uint32_t *)fq->timeline_ufo.va;
				__asm__ volatile("dmb ld" ::: "memory");
				uint32_t fcur = *fu;
				if ((int32_t)(fq->seqno - fcur) >= 56) {
					uint32_t wait_target = fq->seqno - 55u;
					uint64_t tw0 = pvr_now_us();
					(void)pvr_wait_ufo(fq, wait_target, 5000u);
					uint64_t twd = pvr_now_us() - tw0;
					gStatWaitUs += twd;
					gStatWaitBp++;
					if (twd > gStatMaxWaitUs) gStatMaxWaitUs = twd;
					__asm__ volatile("dmb ld" ::: "memory");
					fcur = *fu;
				}
				fq->done_seq = fcur;
			}
			{
				volatile uint32_t *gu = (volatile uint32_t *)gq->timeline_ufo.va;
				__asm__ volatile("dmb ld" ::: "memory");
				uint32_t gcur = *gu;
				if ((int32_t)(gq->seqno - gcur) >= 56) {
					uint32_t wait_target = gq->seqno - 55u;
					uint64_t tw0 = pvr_now_us();
					(void)pvr_wait_ufo(gq, wait_target, 5000u);
					uint64_t twd = pvr_now_us() - tw0;
					gStatWaitUs += twd;
					gStatWaitBp++;
					if (twd > gStatMaxWaitUs) gStatMaxWaitUs = twd;
					__asm__ volatile("dmb ld" ::: "memory");
					gcur = *gu;
				}
				gq->done_seq = gcur;
			}
			uint32_t gseq = ++gq->seqno;
			uint32_t fseq = ++fq->seqno;
			uint32_t gref = gNextJobRef++, fref = gNextJobRef++;

			gcmd.cmd_shared.hwrt_data_fw_addr = hwrt_fw;
			gcmd.flags = conv_geom_flags(j->flags);
			gcmd.partial_render_geom_frag_fence.addr = gq->timeline_ufo.fw_addr;
			gcmd.partial_render_geom_frag_fence.value = gseq - 1u;

			fcmd.cmd_shared.hwrt_data_fw_addr = hwrt_fw;
			fcmd.flags = conv_frag_flags(jf->flags);

			struct rogue_fwif_ufo ufo_g = { gq->timeline_ufo.fw_addr, gseq };
			struct rogue_fwif_ufo ufo_f = { fq->timeline_ufo.fw_addr, fseq };
			/* Order in GPU firmware (no CPU wait): wait for prior FRAG on same HWRT slot
			 * and any pending TRANSFER_FRAG/COMPUTE/other-context queues before GEOM. */
			if (need_same_fq_hw_fence) {
				struct rogue_fwif_ufo ufo_hw = { fq->timeline_ufo.fw_addr, hw_fseq };
				pvr_cccb_write(gq, PVR_CCB_CMD_FENCE_PR, &ufo_hw, sizeof(ufo_hw), 0, 0);
				gStatHwFence++;
			}
			emitCrossQueueFences(gq, fq);
			pvr_cccb_write(gq, PVR_CCB_CMD_GEOM, &gcmd, sizeof(gcmd), gref, gref);
			pvr_cccb_write(gq, PVR_CCB_CMD_UPDATE, &ufo_g, sizeof(ufo_g), 0, 0);
			pvr_rec_job(gref, 0, ctx->ctx_id, j->hwrt.set_handle, j->flags, j->cmd_stream_len,
			    gcmd.regs.vdm_ctrl_stream_base, gcmd.regs.tpu_border_colour_table, gcmd.regs.ppp_ctrl);

			pvr_cccb_write(fq, PVR_CCB_CMD_FENCE_PR, &ufo_g, sizeof(ufo_g), 0, 0);
			pvr_cccb_write(fq, frag_is_pr ? PVR_CCB_CMD_FRAG_PR : PVR_CCB_CMD_FRAG,
			    &fcmd, sizeof(fcmd), fref, fref);
			pvr_rec_job(fref, frag_is_pr ? 11u : 1u, ctx->ctx_id, j->hwrt.set_handle, jf->flags, jf->cmd_stream_len,
			    fcmd.regs.pds_bgnd[0], fcmd.regs.pbe_word[0][0], fcmd.regs.tpu_border_colour_table);
			if (tripled) {
				uint32_t fref2 = gNextJobRef++;
				fcmd2.cmd_shared.hwrt_data_fw_addr = hwrt_fw;
				fcmd2.flags = conv_frag_flags(jf2->flags);
				pvr_cccb_write(fq, PVR_CCB_CMD_FRAG, &fcmd2, sizeof(fcmd2), fref2, fref2);
				pvr_rec_job(fref2, 1u, ctx->ctx_id, j->hwrt.set_handle, jf2->flags, jf2->cmd_stream_len,
				    fcmd2.regs.pds_bgnd[0], fcmd2.regs.pbe_word[0][0], fcmd2.regs.tpu_border_colour_table);
			}
			pvr_cccb_write(fq, PVR_CCB_CMD_UPDATE, &ufo_f, sizeof(ufo_f), 0, 0);

			uint8_t kcmd[PVR_CCB_CMD_SIZE];
			bzero(kcmd, sizeof(kcmd));
			*(uint32_t *)kcmd = PVR_KCCB_CMD_COMBINED_GEOM_FRAG;
			struct rogue_fwif_kccb_cmd_combined_geom_frag_kick_data *ck =
			    (struct rogue_fwif_kccb_cmd_combined_geom_frag_kick_data *)(kcmd + 8);
			fill_kick_data(&ck->geom_cmd_kick_data, gq, ctx->fw_ctx.fw_addr, hwrt_fw);
			fill_kick_data(&ck->frag_cmd_kick_data, fq, ctx->fw_ctx.fw_addr,
			    (frag_is_pr && !tripled) ? 0 : hwrt_fw);

			OSIncrementAtomic((SInt32 *)&gPvrSubmits);
			uint32_t kslot = 0;
			bool ok_wait = mtk_pvr_kccb_send_async(kcmd, &kslot);
			if (tripled) gStatTripled++;
			else gStatPaired++;
			if (ok_wait) {
				hw->last_fq[di] = fq;
				hw->last_fseq[di] = fseq;
				uint64_t kick_gen = 0;
				if (gPvrFenceLock != NULL) {
					IOLockLock(gPvrFenceLock);
					kick_gen = ++gPvrFenceGen;
					struct pvr_fence_ent *fe = &gPvrFences[gPvrFenceIdx++ & PVR_FENCE_RING_MASK];
					fe->gen = kick_gen;
					fe->ufo = (volatile uint32_t *)fq->timeline_ufo.va;
					fe->seq = fseq;
					fe->owner = fq;
					IOLockUnlock(gPvrFenceLock);
				}
				if (kick_gen != 0) {
					for (int k = 0; k < 2; k++) {
						uint32_t fh = hw->fl_handles[k];
						if (fh > 0 && fh <= PVR_MAX_FREELISTS && fFreeLists[fh - 1u].used &&
						    kick_gen > fFreeLists[fh - 1u].last_use_gen) {
							fFreeLists[fh - 1u].last_use_gen = kick_gen;
						}
					}
				}
			} else {
				OSIncrementAtomic((SInt32 *)&gPvrSubmitFails);
				mtk_pvr_fw_flush(gq->timeline_ufo.va, 64);
				mtk_pvr_fw_flush(fq->timeline_ufo.va, 64);
				mtk_pvr_fw_flush(gq->cccb_ctl.va, 64);
				mtk_pvr_fw_flush(fq->cccb_ctl.va, 64);
				hakios_keep("HakiosPVR: combined kick failed kslot=%u cnt=%u gf=%#x ff=%#x pr=%u gw=%u/%u(want %u) fw=%u/%u(want %u) gseq=%u/%u fseq=%u/%u irqs=%u",
				    kslot, count, j->flags, jf->flags, frag_is_pr ? 1u : 0u,
				    ((volatile uint32_t *)gq->cccb_ctl.va)[0], ((volatile uint32_t *)gq->cccb_ctl.va)[1], gq->woff,
				    ((volatile uint32_t *)fq->cccb_ctl.va)[0], ((volatile uint32_t *)fq->cccb_ctl.va)[1], fq->woff,
				    *(volatile uint32_t *)gq->timeline_ufo.va, gseq,
				    *(volatile uint32_t *)fq->timeline_ufo.va, fseq,
				    mtk_pvr_irq_count());
				if (ctx->vm_handle > 0 && ctx->vm_handle <= PVR_MAX_VM_CTXS) {
					struct pvr_vm_slot *vs = &fVmSlots[ctx->vm_handle - 1u];
					uint64_t vdm = gcmd.regs.vdm_ctrl_stream_base;
					uint64_t pte = vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, vdm) : 0ULL;
					uint64_t pc_pa = vs->vm ? mtk_pvr_vm_pc_pa(vs->vm) : 0ULL;
					hakios_keep("HakiosPVR: GEOM vdm=%#llx pte=%#llx pc=%#llx tpu=%#x ppp=%#x psg=%#x bct=%#llx",
					    (unsigned long long)vdm, (unsigned long long)pte, (unsigned long long)pc_pa,
					    gcmd.regs.tpu, gcmd.regs.ppp_ctrl, gcmd.regs.te_psg,
					    (unsigned long long)gcmd.regs.tpu_border_colour_table);
					if (vs->maps != NULL) {
						uint32_t vdm_dw[24];
						bool have_vdm = false;
						bzero(vdm_dw, sizeof(vdm_dw));
						for (uint32_t m = 0; m < PVR_MAX_VM_MAPS; m++) {
							if (vs->maps[m].used &&
							    vdm >= vs->maps[m].device_addr &&
							    vdm + 96u <= vs->maps[m].device_addr + vs->maps[m].size) {
								struct pvr_bo *vbo = getBO(vs->maps[m].bo_handle);
								IOBufferMemoryDescriptor *vb = vbo ? OSDynamicCast(IOBufferMemoryDescriptor, vbo->memory) : NULL;
								if (vb != NULL) {
									uint64_t off = vs->maps[m].bo_offset + (vdm - vs->maps[m].device_addr);
									uint32_t *dw = (uint32_t *)((uint8_t *)vb->getBytesNoCopy() + off);
									memcpy(vdm_dw, dw, sizeof(vdm_dw));
									have_vdm = true;
									hakios_keep("HakiosPVR: VDM bo=%u off=%#llx [0..7]=%#x %#x %#x %#x %#x %#x %#x %#x",
									    vs->maps[m].bo_handle, (unsigned long long)off,
									    dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7]);
									hakios_keep("HakiosPVR: VDM [8..15]=%#x %#x %#x %#x %#x %#x %#x %#x",
									    dw[8], dw[9], dw[10], dw[11], dw[12], dw[13], dw[14], dw[15]);
									hakios_keep("HakiosPVR: VDM [16..23]=%#x %#x %#x %#x %#x %#x %#x %#x",
									    dw[16], dw[17], dw[18], dw[19], dw[20], dw[21], dw[22], dw[23]);
								}
								break;
							}
						}
						if (have_vdm && vs->vm != NULL) {
							uint64_t pds_d = 0xDA00000000ULL | (uint64_t)(vdm_dw[1] & 0xFFFFFFF0u);
							uint64_t pds_c = 0xDA00000000ULL | (uint64_t)(vdm_dw[2] & 0xFFFFFFF0u);
							uint64_t ppp   = ((uint64_t)(vdm_dw[3] & 0xFFu) << 32) | (uint64_t)(vdm_dw[4] & 0xFFFFFFFCu);
							uint64_t vs_d  = 0xDA00000000ULL | (uint64_t)(vdm_dw[6] & 0xFFFFFFF0u);
							uint64_t vs_c  = 0xDA00000000ULL | (uint64_t)(vdm_dw[7] & 0xFFFFFFF0u);
							hakios_keep("HakiosPVR: PTE pds=%#llx/%#llx ppp=%#llx vs=%#llx/%#llx bct=%#llx pte0=%#llx",
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, pds_d),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, pds_c),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, ppp),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, vs_d),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, vs_c),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, gcmd.regs.tpu_border_colour_table),
							    (unsigned long long)mtk_pvr_vm_lookup_pte(vs->vm, 0ULL));
							static bool gSecDumped;
							if (!gSecDumped) {
								gSecDumped = true;
								uint32_t ppp_sz = (vdm_dw[3] >> 8) & 0xFFu;
								if (ppp_sz == 0 || ppp_sz > 32u) ppp_sz = 26u;
								pvr_dump_gpu_va(vs, fBuffers, "PPP", ppp, ppp_sz);
								uint64_t idx_va = ((uint64_t)(vdm_dw[10] & 0xFFu) << 32) | (uint64_t)(vdm_dw[11] & ~1u);
								pvr_dump_gpu_va(vs, fBuffers, "IDX", idx_va, 8u);
								uint32_t ppp2_sz = (vdm_dw[13] >> 8) & 0xFFu;
								uint64_t ppp2_va = ((uint64_t)(vdm_dw[13] & 0xFFu) << 32) | (uint64_t)(vdm_dw[14] & ~3u);
								if (ppp2_sz > 0 && ppp2_sz <= 16u && ppp2_va != 0) {
									pvr_dump_gpu_va(vs, fBuffers, "PPP2", ppp2_va, ppp2_sz);
								}
								uint32_t pdsd[8], vsd[16];
								bzero(pdsd, sizeof(pdsd));
								bzero(vsd, sizeof(vsd));
								bool ok_pdsd = pvr_dump_gpu_va(vs, fBuffers, "PDSD", pds_d, 8u, pdsd, 8u);
								pvr_dump_gpu_va(vs, fBuffers, "PDSC", pds_c, 8u);
								bool ok_vsd = pvr_dump_gpu_va(vs, fBuffers, "VSD", vs_d, 16u, vsd, 16u);
								pvr_dump_gpu_va(vs, fBuffers, "VSC", vs_c, 24u);
								if (ok_pdsd) {
									uint64_t d0 = ((uint64_t)(pdsd[1] & 0xFFu) << 32) | (uint64_t)pdsd[0];
									uint64_t d1 = ((uint64_t)(pdsd[3] & 0xFFu) << 32) | (uint64_t)pdsd[2];
									if (d0 != 0) pvr_dump_gpu_va(vs, fBuffers, "D0", d0, 16u);
									if (d1 != 0) pvr_dump_gpu_va(vs, fBuffers, "D1", d1, 8u);
								}
								if (ok_vsd) {
									uint64_t usc = 0xE000000000ULL | (uint64_t)(vsd[0] & ~3u);
									uint64_t vb_va = ((uint64_t)(vsd[5] & 0xFFu) << 32) | (uint64_t)vsd[4];
									pvr_dump_gpu_va(vs, fBuffers, "USC", usc, 16u);
									if (vb_va != 0) pvr_dump_gpu_va(vs, fBuffers, "VB", vb_va, 16u);
								}
								hakios_keep("HakiosPVR: FWCTX=%#x gq=%#x fq=%#x hwrt=%#x",
								    ctx->fw_ctx.fw_addr, gq->cccb.fw_addr, fq->cccb.fw_addr, hwrt_fw);
							}
						}
					}
					if (j->hwrt.set_handle > 0 && j->hwrt.set_handle <= PVR_MAX_HWRTS) {
						struct rogue_fwif_hwrtdata *rt =
						    (struct rogue_fwif_hwrtdata *)fHwrts[j->hwrt.set_handle - 1u].rt_fw[j->hwrt.data_index].va;
						if (rt != NULL) {
							hakios_keep("HakiosPVR: HWRT[%u/%u] ml=%#llx(%#llx) vh=%#llx(%#llx) tpc=%#llx(%#llx) rgn=%#llx(%#llx)",
							    j->hwrt.set_handle, j->hwrt.data_index,
							    (unsigned long long)rt->pm_mlist_dev_addr,
							    (unsigned long long)(vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, rt->pm_mlist_dev_addr) : 0ULL),
							    (unsigned long long)rt->vheap_table_dev_addr,
							    (unsigned long long)(vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, rt->vheap_table_dev_addr) : 0ULL),
							    (unsigned long long)rt->tail_ptrs_dev_addr,
							    (unsigned long long)(vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, rt->tail_ptrs_dev_addr) : 0ULL),
							    (unsigned long long)rt->rgn_header_dev_addr,
							    (unsigned long long)(vs->vm ? mtk_pvr_vm_lookup_pte(vs->vm, rt->rgn_header_dev_addr) : 0ULL));
							for (uint32_t fi = 0; fi < PVR_MAX_FREELISTS; fi++) {
								if (fFreeLists[fi].used && fFreeLists[fi].fw_obj.fw_addr == rt->freelists_fw_addr[0]) {
									volatile uint32_t *fdw = (volatile uint32_t *)fFreeLists[fi].fw_obj.va;
									uint64_t fl_par = mtk_pvr_va_par(fFreeLists[fi].fw_obj.va);
									uint32_t fl_mpte = mtk_pvr_fw_lookup_pte(rt->freelists_fw_addr[0]);
									uint64_t rt_par = mtk_pvr_va_par(fHwrts[j->hwrt.set_handle - 1u].rt_fw[j->hwrt.data_index].va);
									uint32_t rt_mpte = mtk_pvr_fw_lookup_pte(hwrt_fw);
									hakios_keep("HakiosPVR: FL_LIVE fw=%#x id=%u par=%#llx mpte=%#x rt_par=%#llx rt_mpte=%#x",
									    rt->freelists_fw_addr[0], fFreeLists[fi].fw_id,
									    (unsigned long long)fl_par, fl_mpte,
									    (unsigned long long)rt_par, rt_mpte);
									hakios_keep("HakiosPVR: FL_DW d0..7=%#x %#x %#x %#x %#x %#x %#x %#x d8..11=%#x %#x %#x %#x",
									    fdw[0], fdw[1], fdw[2], fdw[3], fdw[4], fdw[5], fdw[6], fdw[7],
									    fdw[8], fdw[9], fdw[10], fdw[11]);
									break;
								}
							}
						}
					}
				}
				mtk_pvr_dump_slot(kslot);
				mtk_pvr_dump_fault("combined");
				pvr_dump_last_jobs();
				reconstructPendingFreeLists();
				ret = kIOReturnTimeout;
				break;
			}
			i += tripled ? 2u : 1u; /* consumed paired/tripled fragment job(s) */
			continue;
		}

		/* Standalone job (GEOM, FRAG, COMPUTE, or TRANSFER_FRAG) */
		uint8_t *sbuf = (uint8_t *)IOMallocData(j->cmd_stream_len);
		if (!sbuf || copyin((user_addr_t)j->cmd_stream, sbuf, j->cmd_stream_len) != 0) {
			if (sbuf) IOFreeData(sbuf, j->cmd_stream_len);
			ret = kIOReturnVMError;
			break;
		}
		union {
			struct rogue_fwif_cmd_geom geom;
			struct rogue_fwif_cmd_frag frag;
			struct rogue_fwif_cmd_compute comp;
			struct rogue_fwif_cmd_transfer xfer;
		} ucmd;
		bzero(&ucmd, sizeof(ucmd));

		struct pvr_queue_slot *q = NULL;
		uint32_t ccb_type = 0, cmd_sz = 0, hwrt_fw = 0;
		bool ok = false;

		if (j->type == DRM_PVR_JOB_TYPE_GEOMETRY && ctx->type == DRM_PVR_CTX_TYPE_RENDER) {
			if (j->hwrt.set_handle > 0 && j->hwrt.set_handle <= PVR_MAX_HWRTS &&
			    fHwrts[j->hwrt.set_handle - 1u].used && j->hwrt.data_index < 2u) {
				hwrt_fw = fHwrts[j->hwrt.set_handle - 1u].rt_fw[j->hwrt.data_index].fw_addr;
				ok = pvr_stream_parse(sbuf, j->cmd_stream_len, kGeomStream,
				    (uint32_t)(sizeof(kGeomStream) / sizeof(kGeomStream[0])),
				    1u << 0, (uint16_t)offsetof(struct rogue_fwif_cmd_geom, regs.tpu),
				    (uint8_t *)&ucmd.geom, sizeof(ucmd.geom));
				ucmd.geom.cmd_shared.hwrt_data_fw_addr = hwrt_fw;
				ucmd.geom.flags = conv_geom_flags(j->flags);
				q = &ctx->q[0];
				ccb_type = PVR_CCB_CMD_GEOM;
				cmd_sz = sizeof(ucmd.geom);
			}
		} else if (j->type == DRM_PVR_JOB_TYPE_FRAGMENT && ctx->type == DRM_PVR_CTX_TYPE_RENDER) {
			if (j->hwrt.set_handle > 0 && j->hwrt.set_handle <= PVR_MAX_HWRTS &&
			    fHwrts[j->hwrt.set_handle - 1u].used && j->hwrt.data_index < 2u) {
				hwrt_fw = fHwrts[j->hwrt.set_handle - 1u].rt_fw[j->hwrt.data_index].fw_addr;
				ok = pvr_stream_parse(sbuf, j->cmd_stream_len, kFragStream,
				    (uint32_t)(sizeof(kFragStream) / sizeof(kFragStream[0])),
				    1u << 1, (uint16_t)offsetof(struct rogue_fwif_cmd_frag, regs.tpu),
				    (uint8_t *)&ucmd.frag, sizeof(ucmd.frag));
				ucmd.frag.cmd_shared.hwrt_data_fw_addr = hwrt_fw;
				ucmd.frag.flags = conv_frag_flags(j->flags);
				q = &ctx->q[1];
				ccb_type = (j->flags & (1u << 6)) ? PVR_CCB_CMD_FRAG_PR : PVR_CCB_CMD_FRAG;
				cmd_sz = sizeof(ucmd.frag);
			}
		} else if (j->type == DRM_PVR_JOB_TYPE_COMPUTE && ctx->type == DRM_PVR_CTX_TYPE_COMPUTE) {
			ok = pvr_stream_parse(sbuf, j->cmd_stream_len, kComputeStream,
			    (uint32_t)(sizeof(kComputeStream) / sizeof(kComputeStream[0])),
			    1u << 0, (uint16_t)offsetof(struct rogue_fwif_cmd_compute, regs.tpu),
			    (uint8_t *)&ucmd.comp, sizeof(ucmd.comp));
			ucmd.comp.flags = ((j->flags & 1u) ? (1u << 2) : 0u) | ((j->flags & 2u) ? (1u << 5) : 0u);
			q = &ctx->q[0];
			ccb_type = PVR_CCB_CMD_CDM;
			cmd_sz = sizeof(ucmd.comp);
		} else if (j->type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG && ctx->type == DRM_PVR_CTX_TYPE_TRANSFER_FRAG) {
			ok = pvr_stream_parse(sbuf, j->cmd_stream_len, kTransferStream,
			    (uint32_t)(sizeof(kTransferStream) / sizeof(kTransferStream[0])),
			    0, 0, (uint8_t *)&ucmd.xfer, sizeof(ucmd.xfer));
			ucmd.xfer.flags = (j->flags & 1u) ? (1u << 1) : 0u;
			q = &ctx->q[0];
			ccb_type = PVR_CCB_CMD_TQ_3D;
			cmd_sz = sizeof(ucmd.xfer);
		}
		IOFreeData(sbuf, j->cmd_stream_len);

		if (!ok || q == NULL) {
			ret = kIOReturnBadArgument;
			break;
		}
		bool async_single = (j->type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG ||
		    j->type == DRM_PVR_JOB_TYPE_COMPUTE);
		if (async_single) {
			volatile uint32_t *qu = (volatile uint32_t *)q->timeline_ufo.va;
			__asm__ volatile("dmb ld" ::: "memory");
			uint32_t qcur = *qu;
			if ((int32_t)(q->seqno - qcur) >= 56) {
				uint32_t wait_target = q->seqno - 55u;
				uint64_t tw0 = pvr_now_us();
				(void)pvr_wait_ufo(q, wait_target, 5000u);
				uint64_t twd = pvr_now_us() - tw0;
				gStatWaitUs += twd;
				gStatWaitBp++;
				if (twd > gStatMaxWaitUs) gStatMaxWaitUs = twd;
				__asm__ volatile("dmb ld" ::: "memory");
				qcur = *qu;
			}
			q->done_seq = qcur;
			emitCrossQueueFences(q, NULL);
		} else {
			(void)waitAllQueuesIdle(5000u, false);
		}
		uint32_t seq = ++q->seqno;
		uint32_t jref = gNextJobRef++;
		struct rogue_fwif_ufo ufo = { q->timeline_ufo.fw_addr, seq };
		pvr_cccb_write(q, ccb_type, &ucmd, cmd_sz, jref, jref);
		pvr_cccb_write(q, PVR_CCB_CMD_UPDATE, &ufo, sizeof(ufo), 0, 0);
		if (j->type == DRM_PVR_JOB_TYPE_GEOMETRY) {
			pvr_rec_job(jref, 0, ctx->ctx_id, j->hwrt.set_handle, j->flags, j->cmd_stream_len,
			    ucmd.geom.regs.vdm_ctrl_stream_base, ucmd.geom.regs.tpu_border_colour_table, ucmd.geom.regs.ppp_ctrl);
		} else if (j->type == DRM_PVR_JOB_TYPE_FRAGMENT) {
			pvr_rec_job(jref, 1, ctx->ctx_id, j->hwrt.set_handle, j->flags, j->cmd_stream_len,
			    ucmd.frag.regs.pds_bgnd[0], ucmd.frag.regs.pbe_word[0][0], ucmd.frag.regs.tpu_border_colour_table);
		} else if (j->type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG) {
			pvr_rec_job(jref, 3, ctx->ctx_id, 0, j->flags, j->cmd_stream_len,
			    ucmd.xfer.regs.pds_bgnd0_base, ucmd.xfer.regs.pbe_wordx_mrty[0], ucmd.xfer.regs.isp_mtile_base);
		} else {
			pvr_rec_job(jref, j->type, ctx->ctx_id, 0, j->flags, j->cmd_stream_len,
			    ucmd.comp.regs.cdm_ctrl_stream_base, ucmd.comp.regs.tpu_border_colour_table, 0);
		}

		uint8_t kcmd[PVR_CCB_CMD_SIZE];
		bzero(kcmd, sizeof(kcmd));
		*(uint32_t *)kcmd = PVR_KCCB_CMD_KICK;
		fill_kick_data((struct rogue_fwif_kccb_cmd_kick_data *)(kcmd + 8), q, ctx->fw_ctx.fw_addr, hwrt_fw);

		OSIncrementAtomic((SInt32 *)&gPvrSubmits);
		uint32_t kslot = 0;
		bool ok_wait;
		if (async_single) {
			ok_wait = mtk_pvr_kccb_send_async(kcmd, &kslot);
			gStatAsyncSingle++;
			if (ok_wait && gPvrFenceLock != NULL) {
				IOLockLock(gPvrFenceLock);
				uint64_t kick_gen = ++gPvrFenceGen;
				struct pvr_fence_ent *fe = &gPvrFences[gPvrFenceIdx++ & PVR_FENCE_RING_MASK];
				fe->gen = kick_gen;
				fe->ufo = (volatile uint32_t *)q->timeline_ufo.va;
				fe->seq = seq;
				fe->owner = q;
				IOLockUnlock(gPvrFenceLock);
			}
		} else {
			uint64_t tw0 = pvr_now_us();
			ok_wait = mtk_pvr_kccb_send_async(kcmd, &kslot) && pvr_wait_ufo(q, seq, 5000u);
			uint64_t twd = pvr_now_us() - tw0;
			gStatSingle++;
			gStatWaitUs += twd;
			if (twd > gStatMaxWaitUs) gStatMaxWaitUs = twd;
			if (twd > 8000u && gStatSubCnt >= 200u) {
				static uint32_t gSlowS;
				if (gSlowS++ < 16u) {
					uint32_t hw_w = 0, hw_h = 0;
					if (j->hwrt.set_handle > 0 && j->hwrt.set_handle <= PVR_MAX_HWRTS) {
						hw_w = fHwrts[j->hwrt.set_handle - 1u].width;
						hw_h = fHwrts[j->hwrt.set_handle - 1u].height;
					}
					hakios_keep("HakiosPVR: SLOW p=0 t=%u %ux%u jf=%#x sl=%u twd=%llu",
					    j->type, hw_w, hw_h, j->flags, j->cmd_stream_len, (unsigned long long)twd);
				}
			}
		}
		if (!ok_wait) {
			OSIncrementAtomic((SInt32 *)&gPvrSubmitFails);
			mtk_pvr_fw_flush(q->timeline_ufo.va, 64);
			mtk_pvr_fw_flush(q->cccb_ctl.va, 64);
			hakios_keep("HakiosPVR: job type=%u timeout kslot=%u (ufo=%u/%u cccb=%u/%u want=%u irqs=%u) jf=%#x slen=%u",
			    j->type, kslot, *(volatile uint32_t *)q->timeline_ufo.va, seq,
			    ((volatile uint32_t *)q->cccb_ctl.va)[0], ((volatile uint32_t *)q->cccb_ctl.va)[1],
			    q->woff, mtk_pvr_irq_count(), j->flags, j->cmd_stream_len);
			if (j->hwrt.set_handle > 0 && j->hwrt.set_handle <= PVR_MAX_HWRTS) {
				struct pvr_hwrt_slot *hw = &fHwrts[j->hwrt.set_handle - 1u];
				hakios_keep("HakiosPVR: HWRT[%u] %ux%u s=%u l=%u",
				    j->hwrt.set_handle, hw->width, hw->height, hw->samples, hw->layers);
			}
			if (j->type == DRM_PVR_JOB_TYPE_FRAGMENT) {
				hakios_keep("HakiosPVR: FRAG f=%#x isp_ctl=%#x zls=%#llx bg0=%#llx pbe0=%#llx/%#llx/%#llx",
				    ucmd.frag.flags, ucmd.frag.regs.isp_ctl,
				    (unsigned long long)ucmd.frag.regs.isp_zlsctl,
				    (unsigned long long)ucmd.frag.regs.pds_bgnd[0],
				    (unsigned long long)ucmd.frag.regs.pbe_word[0][0],
				    (unsigned long long)ucmd.frag.regs.pbe_word[0][1],
				    (unsigned long long)ucmd.frag.regs.pbe_word[0][2]);
			} else if (j->type == DRM_PVR_JOB_TYPE_GEOMETRY) {
				hakios_keep("HakiosPVR: GEOM f=%#x vdm=%#llx ppp=%#x te_psg=%#x",
				    ucmd.geom.flags, (unsigned long long)ucmd.geom.regs.vdm_ctrl_stream_base,
				    ucmd.geom.regs.ppp_ctrl, ucmd.geom.regs.te_psg);
			} else if (j->type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG) {
				hakios_keep("HakiosPVR: TQ3D ctx=%u f=%#x pds0=%#llx mt=%#llx pbe=%#llx/%#llx/%#llx mtsz=%#x rgn=%#x rnd=%#x",
				    ctx->ctx_id, ucmd.xfer.flags,
				    (unsigned long long)ucmd.xfer.regs.pds_bgnd0_base,
				    (unsigned long long)ucmd.xfer.regs.isp_mtile_base,
				    (unsigned long long)ucmd.xfer.regs.pbe_wordx_mrty[0],
				    (unsigned long long)ucmd.xfer.regs.pbe_wordx_mrty[1],
				    (unsigned long long)ucmd.xfer.regs.pbe_wordx_mrty[2],
				    ucmd.xfer.regs.isp_mtile_size,
				    ucmd.xfer.regs.isp_rgn,
				    ucmd.xfer.regs.isp_render);
			}
			mtk_pvr_dump_slot(kslot);
			mtk_pvr_dump_fault("single");
			pvr_dump_last_jobs();
			reconstructPendingFreeLists();
			ret = kIOReturnTimeout;
			break;
		}
	}
	IODelete(jobs, struct drm_pvr_job, count);
	gStatSubCnt++;
	uint64_t sub_dt = pvr_now_us() - t_enter;
	gStatSubUs += sub_dt;
	if (sub_dt > gIoMaxSubUs) gIoMaxSubUs = sub_dt;
	if (gPvrStats && (gStatSubCnt % 1000u) == 0u) {
		uint64_t denom = gStatTripled + gStatPaired + gStatSingle + gStatAsyncSingle;
		hakios_keep("HakiosPVR: STAT sub=%llu t=%llu p=%llu a=%llu s=%llu hwf=%llu bp=%llu avg_sub=%llu avg_wait=%llu max_wait=%llu mmu=%llu(%llu) map=%llu(%llu)",
		    (unsigned long long)gStatSubCnt,
		    (unsigned long long)gStatTripled,
		    (unsigned long long)gStatPaired,
		    (unsigned long long)gStatAsyncSingle,
		    (unsigned long long)gStatSingle,
		    (unsigned long long)gStatHwFence,
		    (unsigned long long)gStatWaitBp,
		    (unsigned long long)(gStatSubUs / 1000u),
		    (unsigned long long)(gStatWaitUs / (denom ? denom : 1u)),
		    (unsigned long long)gStatMaxWaitUs,
		    (unsigned long long)gStatMmuCnt,
		    (unsigned long long)(gStatMmuCnt ? (gStatMmuUs / gStatMmuCnt) : 0u),
		    (unsigned long long)gStatMapCnt,
		    (unsigned long long)(gStatMapCnt ? (gStatMapUs / gStatMapCnt) : 0u));
		hakios_keep("HakiosPVR: IO bo=%llu(%llu h=%llu m=%llu z=%llu) map=%llu(%llu) unmap=%llu(%llu) close=%llu(%llu) hwrt=%llu(%llu) surf=%llu(%llu) sub=%llu(%llu) max=%llu lk=%llu",
		    (unsigned long long)gIoCnt[0], (unsigned long long)gIoUs[0],
		    (unsigned long long)gBoHit, (unsigned long long)gBoMiss, (unsigned long long)gBoZeroUs,
		    (unsigned long long)gIoCnt[1], (unsigned long long)gIoUs[1],
		    (unsigned long long)gIoCnt[2], (unsigned long long)gIoUs[2],
		    (unsigned long long)gIoCnt[3], (unsigned long long)gIoUs[3],
		    (unsigned long long)gIoCnt[4], (unsigned long long)gIoUs[4],
		    (unsigned long long)gIoCnt[5], (unsigned long long)gIoUs[5],
		    (unsigned long long)gIoCnt[6], (unsigned long long)gIoUs[6],
		    (unsigned long long)gIoMaxSubUs, (unsigned long long)gIoLockWaitUs);
		gStatTripled = gStatPaired = gStatSingle = gStatAsyncSingle = gStatHwFence = gStatWaitBp = 0;
		gStatSubUs = gStatWaitUs = gStatMaxWaitUs = 0;
		gStatMmuCnt = gStatMmuUs = gStatMapCnt = gStatMapUs = 0;
		gIoLockWaitUs = gIoMaxSubUs = 0;
		gBoHit = gBoMiss = gBoZeroUs = 0;
		bzero(gIoCnt, sizeof(gIoCnt));
		bzero(gIoUs, sizeof(gIoUs));
	}
	return ret;
}

/* ---- IOSurface import ---- */

IOReturn
HakiosPVRUserClient::handleSurface(struct hakios_pvr_surface *req)
{
	MiniIOSurface *s = MiniIOSurfaceCopy(req->surface);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	uint64_t size = round_page_64(s->info.allocSize);
	req->size = size;
	req->offset = s->info.offset;
	req->rowBytes = s->info.bytesPerRow;
	req->width = s->info.width;
	req->height = s->info.height;
	req->pixelFormat = s->info.pixelFormat;
	req->planes = s->info.planeCount;
	if (req->handle == kHakiosDescribe) {
		req->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < PVR_MAX_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			req->handle = i + 1u;
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
	}
	IOMemoryDescriptor *mem = IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	if (mem == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	struct pvr_bo *slot = NULL;
	uint32_t handle = 0;
	for (uint32_t n = 0; n < PVR_MAX_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % PVR_MAX_BUFFERS;
		if (fBuffers[i].memory == NULL) {
			slot = &fBuffers[i];
			handle = i + 1u;
			fNextBuffer = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		mem->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoResources;
	}
	if (s->kpixels != NULL) {
		mtk_pvr_fw_flush((vm_offset_t)s->kpixels, (size_t)size);
	}
	slot->memory = mem;
	slot->surface = s;
	slot->size = size;
	slot->alloc_size = size;
	slot->flags = DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS;
	slot->pooled = false;
	slot->evicting = false;
	s->gpuBound = true;
	req->handle = handle;
	return kIOReturnSuccess;
}

/* ---- Teardown & Dispatch ---- */

IOReturn
HakiosPVRUserClient::clientClose(void)
{
	IOLockLock(gPvrLock);
	for (uint32_t i = 0; fCtxs && i < PVR_MAX_CONTEXTS; i++) destroyCtxSlot(&fCtxs[i]);
	for (uint32_t i = 0; fHwrts && i < PVR_MAX_HWRTS; i++) destroyHwrtSlot(&fHwrts[i]);
	for (uint32_t i = 0; fFreeLists && i < PVR_MAX_FREELISTS; i++) destroyFreeListSlot(&fFreeLists[i]);
	for (uint32_t i = 0; fVmSlots && i < PVR_MAX_VM_CTXS; i++) destroyVmSlot(&fVmSlots[i]);
	for (uint32_t i = 0; fBuffers && i < PVR_MAX_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) freeBO(&fBuffers[i]);
	}
	fBoPoolCnt = 0;
	fBoPoolBytes = 0;
	while (fHwrtPoolCnt > 0) {
		struct pvr_hwrt_pool_ent *e = &fHwrtPool[--fHwrtPoolCnt];
		mtk_pvr_fw_free_obj(&e->rt_fw[1]);
		mtk_pvr_fw_free_obj(&e->rt_fw[0]);
		mtk_pvr_fw_free_obj(&e->common_fw);
	}
	while (fFlPoolCnt > 0) {
		struct pvr_fl_pool_ent *e = &fFlPool[--fFlPoolCnt];
		mtk_pvr_fw_free_obj(&e->fw_obj);
		OSSafeReleaseNULL(e->pm_backing);
	}
	IOLockUnlock(gPvrLock);
	terminate();
	return kIOReturnSuccess;
}

void
HakiosPVRUserClient::free(void)
{
	if (fCtxs)      { IODelete(fCtxs, struct pvr_ctx_slot, PVR_MAX_CONTEXTS); fCtxs = NULL; }
	if (fHwrts)     { IODelete(fHwrts, struct pvr_hwrt_slot, PVR_MAX_HWRTS); fHwrts = NULL; }
	if (fFreeLists) { IODelete(fFreeLists, struct pvr_freelist_slot, PVR_MAX_FREELISTS); fFreeLists = NULL; }
	if (fVmSlots)   { IODelete(fVmSlots, struct pvr_vm_slot, PVR_MAX_VM_CTXS); fVmSlots = NULL; }
	if (fBuffers)   { IODelete(fBuffers, struct pvr_bo, PVR_MAX_BUFFERS); fBuffers = NULL; }
	IOUserClient::free();
}

IOReturn
HakiosPVRUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOReturn ret = kIOReturnBadArgument;
	IOLockLock(gPvrLock);
	if (type > 0 && type <= PVR_MAX_BUFFERS) {
		struct pvr_bo *b = &fBuffers[type - 1u];
		if (b->memory != NULL && !b->pooled) {
			b->memory->retain();
			*memory = b->memory;
			*options = 0;
			ret = kIOReturnSuccess;
		}
	}
	IOLockUnlock(gPvrLock);
	return ret;
}

IOReturn
HakiosPVRUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch; (void)target; (void)reference;
	union {
		struct drm_gem_close close;
		struct hakios_gem_close_ex close_ex;
		struct drm_pvr_ioctl_dev_query_args dev_query;
		struct drm_pvr_ioctl_create_bo_args create_bo;
		struct drm_pvr_ioctl_get_bo_mmap_offset_args mmap_off;
		struct drm_pvr_ioctl_create_vm_context_args create_vm;
		struct drm_pvr_ioctl_destroy_vm_context_args destroy_vm;
		struct drm_pvr_ioctl_vm_map_args vm_map;
		struct drm_pvr_ioctl_vm_unmap_args vm_unmap;
		struct hakios_vm_unmap_ex vm_unmap_ex;
		struct drm_pvr_ioctl_create_context_args create_ctx;
		struct drm_pvr_ioctl_destroy_context_args destroy_ctx;
		struct drm_pvr_ioctl_create_free_list_args create_fl;
		struct drm_pvr_ioctl_destroy_free_list_args destroy_fl;
		struct drm_pvr_ioctl_create_hwrt_dataset_args create_hwrt;
		struct drm_pvr_ioctl_destroy_hwrt_dataset_args destroy_hwrt;
		struct drm_pvr_ioctl_submit_jobs_args submit;
		struct hakios_pvr_surface surface;
		struct hakios_pvr_show show;
		struct hakios_wait_req wait;
	} r;
	size_t size = args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (!mtk_pvr_ready()) {
		return kIOReturnNotReady;
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	/* Lock-free fast paths: fence queries and per-generation waits use gPvrFenceLock only,
	 * never blocking other threads doing SubmitJobs / CreateBO / VmMap under gPvrLock. */
	if (selector == kHakiosWaitIdle && size >= sizeof(struct hakios_wait_req) &&
	    (r.wait.flags == 2u || r.wait.target_gen != 0)) {
		uint64_t done = 0, cur = 0;
		pvr_query_done_gen(&done, &cur);
		r.wait.done_gen = done;
		r.wait.cur_gen = cur;
		if (r.wait.flags != 2u && done < r.wait.target_gen) {
			if ((r.wait.flags & 1u) != 0) {
				ret = kIOReturnBusy;
			} else {
				hakios_pvr_wait_fence(r.wait.target_gen, 5000u);
				pvr_query_done_gen(&done, &cur);
				r.wait.done_gen = done;
				r.wait.cur_gen = cur;
				if (done < r.wait.target_gen) {
					ret = kIOReturnTimeout;
				}
			}
		}
		if (args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t)size;
		}
		return ret;
	}
	bool unmap_waited = false;
	if (selector == kPvrVmUnmap && size >= sizeof(struct hakios_vm_unmap_ex) &&
	    (r.vm_unmap_ex.flags & 1u)) {
		uint64_t done_gen = 0, cur_gen = 0;
		pvr_query_done_gen(&done_gen, &cur_gen);
		if (r.vm_unmap_ex.retire_gen <= done_gen) {
			r.vm_unmap_ex.flags |= 2u;
		} else {
			hakios_pvr_wait_fence(r.vm_unmap_ex.retire_gen, 5000u);
		}
		unmap_waited = true;
	}

	uint64_t io_tl0 = gPvrStats ? pvr_now_us() : 0;
	IOLockLock(gPvrLock);
	uint64_t io_t0 = gPvrStats ? pvr_now_us() : 0;
	if (gPvrStats) {
		gIoLockWaitUs += (io_t0 - io_tl0);
	}
	if (gPvrStats && fRequests++ < 24u) {
		IOLog("HakiosPVR: req %#x (%zu bytes)\n", selector, size);
	}
	switch (selector) {
	case kPvrDevQuery:
		ret = handleDevQuery(&r.dev_query);
		break;
	case kPvrCreateBO:
		ret = handleCreateBO(&r.create_bo);
		break;
	case kPvrGetBoMmapOffset:
		if (r.mmap_off._padding_4 != 0 || getBO(r.mmap_off.handle) == NULL) {
			ret = kIOReturnNotFound;
		} else {
			r.mmap_off.offset = (uint64_t)r.mmap_off.handle << 14;
		}
		break;
	case kPvrCreateVmContext: {
		uint32_t slot = 0;
		for (uint32_t i = 0; i < PVR_MAX_VM_CTXS; i++) {
			if (fVmSlots[i].vm == NULL) {
				slot = i + 1u;
				break;
			}
		}
		if (slot == 0) { ret = kIOReturnNoResources; break; }
		struct pvr_vm_ctx *vm = mtk_pvr_vm_create();
		struct pvr_vm_mapping *maps = IONewZero(struct pvr_vm_mapping, PVR_MAX_VM_MAPS);
		if (vm == NULL || maps == NULL) {
			if (vm) mtk_pvr_vm_destroy(vm);
			if (maps) IODelete(maps, struct pvr_vm_mapping, PVR_MAX_VM_MAPS);
			ret = kIOReturnNoMemory;
			break;
		}
		fVmSlots[slot - 1u].vm = vm;
		fVmSlots[slot - 1u].maps = maps;
		for (uint32_t bi = 0; bi < PVR_VM_MAP_BUCKETS; bi++) {
			fVmSlots[slot - 1u].map_head[bi] = -1;
		}
		for (uint32_t mi = 0; mi + 1u < PVR_MAX_VM_MAPS; mi++) {
			maps[mi].next = (int32_t)(mi + 1u);
		}
		maps[PVR_MAX_VM_MAPS - 1u].next = -1;
		fVmSlots[slot - 1u].map_free = 0;
		r.create_vm.handle = slot;
		OSIncrementAtomic((SInt32 *)&gPvrVmContexts);
		break;
	}
	case kPvrDestroyVmContext:
		if (r.destroy_vm._padding_4 != 0 || r.destroy_vm.handle == 0 ||
		    r.destroy_vm.handle > PVR_MAX_VM_CTXS || fVmSlots[r.destroy_vm.handle - 1u].vm == NULL) {
			ret = kIOReturnNotFound;
		} else {
			destroyVmSlot(&fVmSlots[r.destroy_vm.handle - 1u]);
		}
		break;
	case kPvrVmMap:
		ret = handleVmMap(&r.vm_map);
		break;
	case kPvrVmUnmap:
		if (!unmap_waited) {
			(void)waitVmQueuesIdle(r.vm_unmap.vm_context_handle, 5000u);
		}
		ret = handleVmUnmap(&r.vm_unmap);
		break;
	case kPvrCreateFreeList:
		ret = handleCreateFreeList(&r.create_fl);
		break;
	case kPvrDestroyFreeList:
		if (r.destroy_fl._padding_4 != 0 || r.destroy_fl.handle == 0 ||
		    r.destroy_fl.handle > PVR_MAX_FREELISTS || !fFreeLists[r.destroy_fl.handle - 1u].used) {
			ret = kIOReturnNotFound;
		} else {
			destroyFreeListSlot(&fFreeLists[r.destroy_fl.handle - 1u]);
		}
		break;
	case kPvrCreateHwrtDataset:
		ret = handleCreateHwrt(&r.create_hwrt);
		break;
	case kPvrDestroyHwrtDataset:
		if (r.destroy_hwrt._padding_4 != 0 || r.destroy_hwrt.handle == 0 ||
		    r.destroy_hwrt.handle > PVR_MAX_HWRTS || !fHwrts[r.destroy_hwrt.handle - 1u].used) {
			ret = kIOReturnNotFound;
		} else {
			destroyHwrtSlot(&fHwrts[r.destroy_hwrt.handle - 1u]);
		}
		break;
	case kPvrCreateContext:
		ret = handleCreateContext(&r.create_ctx);
		break;
	case kPvrDestroyContext:
		if (r.destroy_ctx._padding_4 != 0 || r.destroy_ctx.handle == 0 ||
		    r.destroy_ctx.handle > PVR_MAX_CONTEXTS || !fCtxs[r.destroy_ctx.handle - 1u].used) {
			ret = kIOReturnNotFound;
		} else {
			destroyCtxSlot(&fCtxs[r.destroy_ctx.handle - 1u]);
		}
		break;
	case kPvrSubmitJobs:
		ret = handleSubmitJobs(&r.submit);
		if (ret == kIOReturnSuccess && (++fClientSubmits % 2000u) == 0u) {
			logPoolState("sub2k");
		}
		break;
	case kDrmGemClose: {
		if (size >= sizeof(struct hakios_gem_close_ex)) {
			if (r.close_ex.mode == 1u) {
				uint32_t cnt = r.close_ex.evict_cnt <= 16u ? r.close_ex.evict_cnt : 16u;
				for (uint32_t i = 0; i < cnt; i++) {
					uint32_t eh = r.close_ex.evict[i];
					if (eh > 0 && eh <= PVR_MAX_BUFFERS && fBuffers[eh - 1u].evicting) {
						freeBO(&fBuffers[eh - 1u]);
					}
				}
			} else {
				r.close_ex.evict_cnt = 0;
				struct pvr_bo *b = getBO(r.close_ex.handle);
				if (b != NULL) {
					freeBO(b, r.close_ex.evict, &r.close_ex.evict_cnt, 16u);
				} else {
					ret = kIOReturnNotFound;
				}
			}
		} else {
			struct pvr_bo *b = getBO(r.close.handle);
			if (b != NULL) freeBO(b);
			else ret = kIOReturnNotFound;
		}
		break;
	}
	case kHakiosWaitIdle: {
		if (r.wait.flags == 2u) {
			if (size >= sizeof(struct hakios_wait_req)) {
				pvr_query_done_gen(&r.wait.done_gen, &r.wait.cur_gen);
			}
			break;
		}
		bool poll_only = (r.wait.flags & 1u) != 0;
		if (size >= sizeof(struct hakios_wait_req) && r.wait.target_gen != 0) {
			uint64_t done = 0, cur = 0;
			pvr_query_done_gen(&done, &cur);
			r.wait.done_gen = done;
			r.wait.cur_gen = cur;
			if (done >= r.wait.target_gen) {
				break;
			}
			if (poll_only) {
				ret = kIOReturnBusy;
				break;
			}
			hakios_pvr_wait_fence(r.wait.target_gen, 5000u);
			pvr_query_done_gen(&done, &cur);
			r.wait.done_gen = done;
			r.wait.cur_gen = cur;
			if (done < r.wait.target_gen) {
				ret = kIOReturnTimeout;
			}
			break;
		}
		bool idle = waitAllQueuesIdle(5000u, poll_only);
		if (!idle) {
			ret = poll_only ? kIOReturnBusy : kIOReturnTimeout;
		}
		break;
	}
	case kHakiosSurface:
		ret = handleSurface(&r.surface);
		break;
	case kHakiosShow: {
		uint64_t bytes = (uint64_t)r.show.rowBytes * r.show.height;
		uint8_t *pixels;
		if (r.show.width == 0 || r.show.width > 4096 || r.show.height == 0 || r.show.height > 4096 ||
		    r.show.rowBytes < 4 * r.show.width || (pixels = (uint8_t *)IOMallocData(bytes)) == NULL) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (copyin((user_addr_t)r.show.pixels, pixels, bytes) != 0) {
			ret = kIOReturnVMError;
		} else {
			MiniIOMobileFramebufferShow(pixels, r.show.width, r.show.height, r.show.rowBytes);
			gPvrShown++;
		}
		IOFreeData(pixels, bytes);
		break;
	}
	default:
		ret = kIOReturnUnsupported;
		break;
	}
	if (gPvrStats) {
		uint64_t io_dt = pvr_now_us() - io_t0;
		int slot = -1;
		if (selector == kPvrCreateBO) slot = 0;
		else if (selector == kPvrVmMap) slot = 1;
		else if (selector == kPvrVmUnmap) slot = 2;
		else if (selector == kDrmGemClose) slot = 3;
		else if (selector == kPvrCreateHwrtDataset || selector == kPvrDestroyHwrtDataset) slot = 4;
		else if (selector == kHakiosSurface) slot = 5;
		else if (selector == kPvrSubmitJobs) slot = 6;
		if (slot >= 0) {
			gIoCnt[slot]++;
			gIoUs[slot] += io_dt;
		}
	}
	IOLockUnlock(gPvrLock);
	if (ret != kIOReturnSuccess && ret != kIOReturnTimeout &&
	    !(selector == kHakiosWaitIdle && ret == kIOReturnBusy)) {
		static uint32_t gErrLog;
		if (gErrLog++ < 16u) {
			hakios_keep("HakiosPVR: sel=%#x err=%#x", selector, ret);
			if (selector == kPvrCreateHwrtDataset) {
				logPoolState("pools");
			}
		}
	}

	if (args->structureOutput != NULL && args->structureOutputSize >= size) {
		memcpy(args->structureOutput, &r, size);
		args->structureOutputSize = (uint32_t)size;
	}
	return ret;
}
