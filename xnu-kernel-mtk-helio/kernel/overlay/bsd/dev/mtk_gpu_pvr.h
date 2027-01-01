/*
 * Shared internal interface between bsd/dev/mtk_gpu.c (PowerVR GE8320 hardware/FW/MMU)
 * and iokit/Kernel/HakiosPVR.cpp (IOService / IOUserClient speaking Imagination DRM UAPI).
 */
#ifndef _MTK_GPU_PVR_H_
#define _MTK_GPU_PVR_H_

#include <mach/vm_types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PVR_CCB_CMD_SIZE                88u
#define PVR_CMD_MAGIC_SHIFTED           (0x2ABCu << 16)
#define PVR_KCCB_CMD_KICK               (101u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_MMUCACHE           (102u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_SLCFLUSHINVAL      (105u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_CLEANUP            (106u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_FREELIST_RECON_UPD (112u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_HEALTH_CHECK       (115u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_KCCB_CMD_COMBINED_GEOM_FRAG (117u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_FREELIST_RECON    (104u | PVR_CMD_MAGIC_SHIFTED)
#define PVR_FWCCB_CMD_CTX_RESET_NOTIFY  (105u | PVR_CMD_MAGIC_SHIFTED)

struct pvr_fw_obj {
	vm_offset_t va;
	uint32_t    size;       /* XNU PAGE_SIZE-rounded kmem_alloc size */
	uint32_t    map_size;   /* 4 KB-rounded MIPS PT mapped size */
	uint32_t    fw_off;     /* offset within 16 MB MIPS FW heap */
	uint32_t    fw_addr;    /* 0xC0000000 | fw_off */
};

struct pvr_vm_ctx;

bool mtk_pvr_ready(void);
uint64_t mtk_pvr_bvnc_packed(void);
uint32_t mtk_pvr_irq_count(void);
void mtk_pvr_wait_irq(uint32_t timeout_ms);
void mtk_pvr_wait_irq_since(uint32_t prev_irqs, uint32_t timeout_ms);
void mtk_pvr_dump_fault(const char *tag);
void mtk_pvr_dump_slot(uint32_t slot);
uint32_t mtk_pvr_take_fl_recon(uint32_t *ids_out, uint32_t max_ids);

bool mtk_pvr_fw_alloc_obj(struct pvr_fw_obj *obj, uint32_t byte_size);
void mtk_pvr_fw_free_obj(struct pvr_fw_obj *obj);
void mtk_pvr_fw_flush(vm_offset_t va, size_t len);
uint32_t mtk_pvr_fw_lookup_pte(uint32_t fw_addr);
uint32_t mtk_pvr_fw_used_pages(void);
uint64_t mtk_pvr_va_par(vm_offset_t va);

bool mtk_pvr_kccb_send_async(const void *cmd88, uint32_t *slot_out);
bool mtk_pvr_kccb_wait_slot(uint32_t slot, uint32_t *rtn_out, uint32_t timeout_ms);
bool mtk_pvr_kccb_send_and_wait(const void *cmd88, uint32_t *rtn_out, uint32_t timeout_ms);
bool mtk_pvr_mmu_flush(void);
bool mtk_pvr_mmu_flush_if_dirty(void);
bool mtk_pvr_slc_flush_inval(bool wait);

struct pvr_vm_ctx *mtk_pvr_vm_create(void);
void mtk_pvr_vm_destroy(struct pvr_vm_ctx *vm);
uint32_t mtk_pvr_vm_fw_mem_ctx_addr(struct pvr_vm_ctx *vm);
uint64_t mtk_pvr_vm_pc_pa(struct pvr_vm_ctx *vm);
bool mtk_pvr_vm_map_pages(struct pvr_vm_ctx *vm, uint64_t gpu_va, const uint64_t *phys_pages,
    uint32_t num_16k_pages, bool read_only, bool pm_fw_protect, bool slc_bypass);
void mtk_pvr_vm_unmap(struct pvr_vm_ctx *vm, uint64_t gpu_va, uint64_t size);
uint64_t mtk_pvr_vm_lookup_pte(struct pvr_vm_ctx *vm, uint64_t gpu_va);

/* Started from mtk_gpu.c once Stage 3A self-test passes (implemented in iokit/Kernel/HakiosPVR.cpp). */
void HakiosPVRStart(void);

#ifdef __cplusplus
}
#endif

#endif /* _MTK_GPU_PVR_H_ */
