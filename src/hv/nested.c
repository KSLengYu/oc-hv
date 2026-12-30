/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch_x86.h"
#include "vmx.h"
#include "nested.h"
#include "hv.h"

extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);

#define PAGE_SIZE_4K        0x1000ULL
#define PAGE_SIZE_2M        0x200000ULL
#define PAGE_SIZE_1G        0x40000000ULL
#define ADDR_MASK_4K        0x000FFFFFFFFFF000ULL
#define ADDR_MASK_2M        0x000FFFFFFFE00000ULL
#define ADDR_MASK_1G        0x000FFFFFC0000000ULL

#define PTE_P               (1ULL << 0)
#define PTE_PS              (1ULL << 7)

#define EFER_LME            (1ULL << 8)
#define EFER_LMA            (1ULL << 10)
#define CPU_BASED_USE_IO_BITMAPS (1U << 25)
#define HOST_IDMAP_LIMIT    (1ULL << 42)

#define RFLAGS_CF           (1ULL << 0)
#define RFLAGS_ZF           (1ULL << 6)
#define RFLAGS_VMX_ERR_MASK (RFLAGS_CF | (1ULL << 2) | (1ULL << 4) | RFLAGS_ZF | (1ULL << 7) | (1ULL << 11))

/* ---------- Helpers ---------- */

static void nested_advance_rip(void) {
    uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
    uint64_t len = vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN);
    vmcs_write(VMCS_GUEST_RIP, rip + len);
}

static void nested_inject_exception(uint32_t vector, bool has_err, uint32_t err) {
    uint32_t info = vector | INTR_INFO_TYPE_HW_EXCEP | INTR_INFO_VALID;
    if (has_err) {
        info |= INTR_INFO_DELIVER_ERRCODE;
        vmcs_write(VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE, err);
    }
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, info);
}

static void vmx_succeed(void) {
    uint64_t rf = vmcs_read(VMCS_GUEST_RFLAGS);
    vmcs_write(VMCS_GUEST_RFLAGS, rf & ~RFLAGS_VMX_ERR_MASK);
    nested_advance_rip();
}

static void vmx_fail_invalid(void) {
    uint64_t rf = vmcs_read(VMCS_GUEST_RFLAGS);
    vmcs_write(VMCS_GUEST_RFLAGS, (rf & ~RFLAGS_VMX_ERR_MASK) | RFLAGS_CF);
    nested_advance_rip();
}

static void vmx_fail_valid(VMCS12_PAGE *vmcs12, uint32_t err_num) {
    if (vmcs12) {
        vmcs12->vm_insn_err = err_num;
    }
    uint64_t rf = vmcs_read(VMCS_GUEST_RFLAGS);
    vmcs_write(VMCS_GUEST_RFLAGS, (rf & ~RFLAGS_VMX_ERR_MASK) | RFLAGS_ZF);
    nested_advance_rip();
}

static uint32_t adjust_ctl(uint32_t desired, uint64_t msr_val) {
    uint32_t allowed0 = (uint32_t)(msr_val & 0xFFFFFFFFU);
    uint32_t allowed1 = (uint32_t)(msr_val >> 32);
    return (desired | allowed0) & allowed1;
}

static bool ranges_overlap(uint64_t a0, uint64_t alen, uint64_t b0, uint64_t blen) {
    if (alen == 0 || blen == 0) return false;
    uint64_t a_last = (a0 <= UINT64_MAX - (alen - 1ULL)) ? (a0 + (alen - 1ULL)) : UINT64_MAX;
    uint64_t b_last = (b0 <= UINT64_MAX - (blen - 1ULL)) ? (b0 + (blen - 1ULL)) : UINT64_MAX;
    return (a0 <= b_last) && (b0 <= a_last);
}

static bool gpa_overlaps_l0_private(const HV_GLOBAL *hv, uint64_t gpa, uint64_t size) {
    if (size == 0 || gpa > UINT64_MAX - size) {
        return true;
    }
    if (hv->arena_pa && hv->arena_bytes) {
        if (ranges_overlap(gpa, size, hv->arena_pa, hv->arena_bytes)) return true;
    }
    if (hv->pool_pa && hv->pool_total_pages) {
        uint64_t plen = (uint64_t)hv->pool_total_pages * PAGE_SIZE_4K;
        if (ranges_overlap(gpa, size, hv->pool_pa, plen)) return true;
    }
    if (hv->dbc_dma_pa) {
        if (ranges_overlap(gpa, size, hv->dbc_dma_pa, DBC_DMA_MIN_BYTES)) return true;
    }
    return false;
}

static bool is_valid_pa_4k(uint64_t pa) {
    return (pa != 0) && ((pa & 0xFFFULL) == 0) && (pa < HOST_IDMAP_LIMIT);
}

static VMCS12_PAGE *get_active_vmcs12(HV_VCPU *vcpu) {
    if (vcpu->nested.vmcs12_gpa == 0 || vcpu->nested.vmcs12_gpa == 0xFFFFFFFFFFFFFFFFULL) {
        return NULL;
    }
    if (gpa_overlaps_l0_private(vcpu->hv, vcpu->nested.vmcs12_gpa, PAGE_SIZE_4K)) {
        return NULL;
    }
    return (VMCS12_PAGE *)(uintptr_t)vcpu->nested.vmcs12_gpa;
}

/* ---------- 4-level Guest Virtual -> Guest Physical Translation ---------- */

static bool gva_to_gpa(uint64_t cr3, uint64_t gva, uint64_t *gpa_out) {
    uint64_t pml4_pa = cr3 & ADDR_MASK_4K;
    if (pml4_pa == 0 || pml4_pa >= HOST_IDMAP_LIMIT) return false;

    uint64_t pml4e = ((uint64_t *)(uintptr_t)pml4_pa)[(gva >> 39) & 0x1FFULL];
    if (!(pml4e & PTE_P)) return false;

    uint64_t pdpt_pa = pml4e & ADDR_MASK_4K;
    if (pdpt_pa == 0 || pdpt_pa >= HOST_IDMAP_LIMIT) return false;
    uint64_t pdpte = ((uint64_t *)(uintptr_t)pdpt_pa)[(gva >> 30) & 0x1FFULL];
    if (!(pdpte & PTE_P)) return false;
    if (pdpte & PTE_PS) {
        uint64_t gpa = (pdpte & ADDR_MASK_1G) | (gva & (PAGE_SIZE_1G - 1ULL));
        if (gpa >= HOST_IDMAP_LIMIT) return false;
        *gpa_out = gpa;
        return true;
    }

    uint64_t pd_pa = pdpte & ADDR_MASK_4K;
    if (pd_pa == 0 || pd_pa >= HOST_IDMAP_LIMIT) return false;
    uint64_t pde = ((uint64_t *)(uintptr_t)pd_pa)[(gva >> 21) & 0x1FFULL];
    if (!(pde & PTE_P)) return false;
    if (pde & PTE_PS) {
        uint64_t gpa = (pde & ADDR_MASK_2M) | (gva & (PAGE_SIZE_2M - 1ULL));
        if (gpa >= HOST_IDMAP_LIMIT) return false;
        *gpa_out = gpa;
        return true;
    }

    uint64_t pt_pa = pde & ADDR_MASK_4K;
    if (pt_pa == 0 || pt_pa >= HOST_IDMAP_LIMIT) return false;
    uint64_t pte = ((uint64_t *)(uintptr_t)pt_pa)[(gva >> 12) & 0x1FFULL];
    if (!(pte & PTE_P)) return false;
    uint64_t gpa = (pte & ADDR_MASK_4K) | (gva & 0xFFFULL);
    if (gpa >= HOST_IDMAP_LIMIT) return false;
    *gpa_out = gpa;
    return true;
}

static bool read_guest_va(const HV_GLOBAL *hv, uint64_t gva, void *dst, size_t len) {
    uint64_t cr3 = vmcs_read(VMCS_GUEST_CR3);
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0;
    while (done < len) {
        uint64_t cur_va = gva + done;
        uint64_t gpa = 0;
        if (!gva_to_gpa(cr3, cur_va, &gpa)) return false;
        size_t chunk = (size_t)(PAGE_SIZE_4K - (gpa & 0xFFFULL));
        if (chunk > len - done) chunk = len - done;
        if (gpa >= HOST_IDMAP_LIMIT || chunk > HOST_IDMAP_LIMIT - gpa) return false;
        if (gpa_overlaps_l0_private(hv, gpa, chunk)) return false;
        memcpy(out + done, (const void *)(uintptr_t)gpa, chunk);
        done += chunk;
    }
    return true;
}

static bool write_guest_va(const HV_GLOBAL *hv, uint64_t gva, const void *src, size_t len) {
    uint64_t cr3 = vmcs_read(VMCS_GUEST_CR3);
    const uint8_t *in = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        uint64_t cur_va = gva + done;
        uint64_t gpa = 0;
        if (!gva_to_gpa(cr3, cur_va, &gpa)) return false;
        size_t chunk = (size_t)(PAGE_SIZE_4K - (gpa & 0xFFFULL));
        if (chunk > len - done) chunk = len - done;
        if (gpa >= HOST_IDMAP_LIMIT || chunk > HOST_IDMAP_LIMIT - gpa) return false;
        if (gpa_overlaps_l0_private(hv, gpa, chunk)) return false;
        memcpy((void *)(uintptr_t)gpa, in + done, chunk);
        done += chunk;
    }
    return true;
}

static uint64_t get_gpr_val(const GUEST_REGS *regs, uint32_t idx) {
    switch (idx & 0xFU) {
        case 0:  return regs->rax;
        case 1:  return regs->rcx;
        case 2:  return regs->rdx;
        case 3:  return regs->rbx;
        case 4:  return vmcs_read(VMCS_GUEST_RSP);
        case 5:  return regs->rbp;
        case 6:  return regs->rsi;
        case 7:  return regs->rdi;
        case 8:  return regs->r8;
        case 9:  return regs->r9;
        case 10: return regs->r10;
        case 11: return regs->r11;
        case 12: return regs->r12;
        case 13: return regs->r13;
        case 14: return regs->r14;
        default: return regs->r15;
    }
}

static void set_gpr_val(GUEST_REGS *regs, uint32_t idx, uint64_t val) {
    switch (idx & 0xFU) {
        case 0:  regs->rax = val; break;
        case 1:  regs->rcx = val; break;
        case 2:  regs->rdx = val; break;
        case 3:  regs->rbx = val; break;
        case 4:  vmcs_write(VMCS_GUEST_RSP, val); break;
        case 5:  regs->rbp = val; break;
        case 6:  regs->rsi = val; break;
        case 7:  regs->rdi = val; break;
        case 8:  regs->r8  = val; break;
        case 9:  regs->r9  = val; break;
        case 10: regs->r10 = val; break;
        case 11: regs->r11 = val; break;
        case 12: regs->r12 = val; break;
        case 13: regs->r13 = val; break;
        case 14: regs->r14 = val; break;
        default: regs->r15 = val; break;
    }
}

static uint64_t decode_vmx_mem_gva(const GUEST_REGS *regs, uint64_t insn_info, uint64_t exit_qual) {
    uint32_t scaling = (uint32_t)(insn_info & 3U);
    uint32_t addr_size = (uint32_t)((insn_info >> 7) & 7U);
    uint32_t seg = (uint32_t)((insn_info >> 15) & 7U);
    uint32_t idx_reg = (uint32_t)((insn_info >> 18) & 0xFU);
    bool idx_invalid = ((insn_info >> 22) & 1U) != 0;
    uint32_t base_reg = (uint32_t)((insn_info >> 23) & 0xFU);
    bool base_invalid = ((insn_info >> 27) & 1U) != 0;

    uint64_t off = exit_qual;
    if (!base_invalid) off += get_gpr_val(regs, base_reg);
    if (!idx_invalid) off += get_gpr_val(regs, idx_reg) << scaling;
    if (addr_size == 1U) off &= 0xFFFFFFFFULL;

    uint64_t base = 0;
    if (seg == 4U) base = vmcs_read(VMCS_GUEST_FS_BASE);
    else if (seg == 5U) base = vmcs_read(VMCS_GUEST_GS_BASE);
    return base + off;
}

/* ---------- VMCS12 Read / Write ---------- */

static bool vmcs12_read_field(const VMCS12_PAGE *v, uint32_t field, uint64_t *out) {
    switch (field) {
        /* 16-bit */
        case VMCS_VPID:                        *out = v->vpid; return true;
        case VMCS_GUEST_ES_SELECTOR:           *out = v->guest_es_sel; return true;
        case VMCS_GUEST_CS_SELECTOR:           *out = v->guest_cs_sel; return true;
        case VMCS_GUEST_SS_SELECTOR:           *out = v->guest_ss_sel; return true;
        case VMCS_GUEST_DS_SELECTOR:           *out = v->guest_ds_sel; return true;
        case VMCS_GUEST_FS_SELECTOR:           *out = v->guest_fs_sel; return true;
        case VMCS_GUEST_GS_SELECTOR:           *out = v->guest_gs_sel; return true;
        case VMCS_GUEST_LDTR_SELECTOR:         *out = v->guest_ldtr_sel; return true;
        case VMCS_GUEST_TR_SELECTOR:           *out = v->guest_tr_sel; return true;
        case VMCS_GUEST_INTR_STATUS:           *out = v->guest_intr_status; return true;
        case VMCS_HOST_ES_SELECTOR:            *out = v->host_es_sel; return true;
        case VMCS_HOST_CS_SELECTOR:            *out = v->host_cs_sel; return true;
        case VMCS_HOST_SS_SELECTOR:            *out = v->host_ss_sel; return true;
        case VMCS_HOST_DS_SELECTOR:            *out = v->host_ds_sel; return true;
        case VMCS_HOST_FS_SELECTOR:            *out = v->host_fs_sel; return true;
        case VMCS_HOST_GS_SELECTOR:            *out = v->host_gs_sel; return true;
        case VMCS_HOST_TR_SELECTOR:            *out = v->host_tr_sel; return true;

        /* 32-bit Control */
        case VMCS_PIN_BASED_VM_EXEC_CONTROL:   *out = v->pin_based_ctl; return true;
        case VMCS_CPU_BASED_VM_EXEC_CONTROL:   *out = v->cpu_based_ctl; return true;
        case VMCS_EXCEPTION_BITMAP:            *out = v->exception_bitmap; return true;
        case VMCS_PAGE_FAULT_ERROR_CODE_MASK:  *out = v->pf_err_mask; return true;
        case VMCS_PAGE_FAULT_ERROR_CODE_MATCH: *out = v->pf_err_match; return true;
        case VMCS_CR3_TARGET_COUNT:            *out = v->cr3_target_count; return true;
        case VMCS_VM_EXIT_CONTROLS:            *out = v->vm_exit_ctl; return true;
        case VMCS_VM_EXIT_MSR_STORE_COUNT:     *out = v->vm_exit_msr_store_cnt; return true;
        case VMCS_VM_EXIT_MSR_LOAD_COUNT:      *out = v->vm_exit_msr_load_cnt; return true;
        case VMCS_VM_ENTRY_CONTROLS:           *out = v->vm_entry_ctl; return true;
        case VMCS_VM_ENTRY_MSR_LOAD_COUNT:     *out = v->vm_entry_msr_load_cnt; return true;
        case VMCS_VM_ENTRY_INTR_INFO_FIELD:    *out = v->vm_entry_intr_info; return true;
        case VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE:*out = v->vm_entry_exc_err; return true;
        case VMCS_VM_ENTRY_INSTRUCTION_LEN:    *out = v->vm_entry_insn_len; return true;
        case VMCS_TPR_THRESHOLD:               *out = v->tpr_threshold; return true;
        case VMCS_SECONDARY_VM_EXEC_CONTROL:   *out = v->secondary_ctl; return true;

        /* 32-bit RO */
        case VMCS_VM_INSTRUCTION_ERROR:        *out = v->vm_insn_err; return true;
        case VMCS_VM_EXIT_REASON:              *out = v->exit_reason; return true;
        case VMCS_VM_EXIT_INTR_INFO:           *out = v->exit_intr_info; return true;
        case VMCS_VM_EXIT_INTR_ERR_CODE:       *out = v->exit_intr_err; return true;
        case VMCS_IDT_VECTORING_INFO:          *out = v->idt_vec_info; return true;
        case VMCS_IDT_VECTORING_ERR_CODE:      *out = v->idt_vec_err; return true;
        case VMCS_VM_EXIT_INSTRUCTION_LEN:     *out = v->exit_insn_len; return true;
        case VMCS_VM_EXIT_INSTRUCTION_INFO:    *out = v->exit_insn_info; return true;

        /* 32-bit Guest & Host */
        case VMCS_GUEST_ES_LIMIT:              *out = v->guest_es_limit; return true;
        case VMCS_GUEST_CS_LIMIT:              *out = v->guest_cs_limit; return true;
        case VMCS_GUEST_SS_LIMIT:              *out = v->guest_ss_limit; return true;
        case VMCS_GUEST_DS_LIMIT:              *out = v->guest_ds_limit; return true;
        case VMCS_GUEST_FS_LIMIT:              *out = v->guest_fs_limit; return true;
        case VMCS_GUEST_GS_LIMIT:              *out = v->guest_gs_limit; return true;
        case VMCS_GUEST_LDTR_LIMIT:            *out = v->guest_ldtr_limit; return true;
        case VMCS_GUEST_TR_LIMIT:              *out = v->guest_tr_limit; return true;
        case VMCS_GUEST_GDTR_LIMIT:            *out = v->guest_gdtr_limit; return true;
        case VMCS_GUEST_IDTR_LIMIT:            *out = v->guest_idtr_limit; return true;
        case VMCS_GUEST_ES_AR_BYTES:           *out = v->guest_es_ar; return true;
        case VMCS_GUEST_CS_AR_BYTES:           *out = v->guest_cs_ar; return true;
        case VMCS_GUEST_SS_AR_BYTES:           *out = v->guest_ss_ar; return true;
        case VMCS_GUEST_DS_AR_BYTES:           *out = v->guest_ds_ar; return true;
        case VMCS_GUEST_FS_AR_BYTES:           *out = v->guest_fs_ar; return true;
        case VMCS_GUEST_GS_AR_BYTES:           *out = v->guest_gs_ar; return true;
        case VMCS_GUEST_LDTR_AR_BYTES:         *out = v->guest_ldtr_ar; return true;
        case VMCS_GUEST_TR_AR_BYTES:           *out = v->guest_tr_ar; return true;
        case VMCS_GUEST_INTERRUPTIBILITY_INFO: *out = v->guest_intr_info; return true;
        case VMCS_GUEST_ACTIVITY_STATE:        *out = v->guest_activity_state; return true;
        case VMCS_GUEST_SMBASE:                *out = v->guest_smbase; return true;
        case VMCS_GUEST_SYSENTER_CS:           *out = v->guest_sysenter_cs; return true;
        case VMCS_GUEST_PREEMPTION_TIMER_VALUE:*out = v->guest_preempt_timer; return true;
        case VMCS_HOST_IA32_SYSENTER_CS:       *out = v->host_sysenter_cs; return true;

        /* 64-bit */
        case VMCS_IO_BITMAP_A:                 *out = v->io_bitmap_a; return true;
        case VMCS_IO_BITMAP_B:                 *out = v->io_bitmap_b; return true;
        case VMCS_MSR_BITMAP:                  *out = v->msr_bitmap; return true;
        case VMCS_VM_EXIT_MSR_STORE_ADDR:      *out = v->exit_msr_store_addr; return true;
        case VMCS_VM_EXIT_MSR_LOAD_ADDR:       *out = v->exit_msr_load_addr; return true;
        case VMCS_VM_ENTRY_MSR_LOAD_ADDR:      *out = v->entry_msr_load_addr; return true;
        case VMCS_EXECUTIVE_VMCS_PTR:          *out = v->executive_vmcs_ptr; return true;
        case VMCS_TSC_OFFSET:                  *out = v->tsc_offset; return true;
        case VMCS_APIC_ACCESS_ADDR:            *out = v->apic_access_addr; return true;
        case VMCS_EPT_POINTER:                 *out = v->ept_pointer; return true;
        case VMCS_GUEST_PHYSICAL_ADDRESS:      *out = v->guest_phys_addr; return true;
        case VMCS_VMCS_LINK_POINTER:           *out = v->vmcs_link_ptr; return true;
        case VMCS_GUEST_IA32_DEBUGCTL:         *out = v->guest_debugctl; return true;
        case VMCS_GUEST_IA32_PAT:              *out = v->guest_pat; return true;
        case VMCS_GUEST_IA32_EFER:             *out = v->guest_efer; return true;
        case VMCS_GUEST_IA32_PERF_GLOBAL_CTRL: *out = v->guest_perf_global_ctrl; return true;
        case VMCS_HOST_IA32_PAT:               *out = v->host_pat; return true;
        case VMCS_HOST_IA32_EFER:              *out = v->host_efer; return true;
        case VMCS_HOST_IA32_PERF_GLOBAL_CTRL:  *out = v->host_perf_global_ctrl; return true;

        /* Natural-width */
        case VMCS_CR0_GUEST_HOST_MASK:         *out = v->cr0_mask; return true;
        case VMCS_CR4_GUEST_HOST_MASK:         *out = v->cr4_mask; return true;
        case VMCS_CR0_READ_SHADOW:             *out = v->cr0_shadow; return true;
        case VMCS_CR4_READ_SHADOW:             *out = v->cr4_shadow; return true;
        case VMCS_CR3_TARGET_VALUE0:           *out = v->cr3_target_val[0]; return true;
        case VMCS_CR3_TARGET_VALUE1:           *out = v->cr3_target_val[1]; return true;
        case VMCS_CR3_TARGET_VALUE2:           *out = v->cr3_target_val[2]; return true;
        case VMCS_CR3_TARGET_VALUE3:           *out = v->cr3_target_val[3]; return true;
        case VMCS_EXIT_QUALIFICATION:          *out = v->exit_qual; return true;
        case VMCS_GUEST_LINEAR_ADDRESS:        *out = v->guest_linear_addr; return true;
        case VMCS_GUEST_CR0:                   *out = v->guest_cr0; return true;
        case VMCS_GUEST_CR3:                   *out = v->guest_cr3; return true;
        case VMCS_GUEST_CR4:                   *out = v->guest_cr4; return true;
        case VMCS_GUEST_ES_BASE:               *out = v->guest_es_base; return true;
        case VMCS_GUEST_CS_BASE:               *out = v->guest_cs_base; return true;
        case VMCS_GUEST_SS_BASE:               *out = v->guest_ss_base; return true;
        case VMCS_GUEST_DS_BASE:               *out = v->guest_ds_base; return true;
        case VMCS_GUEST_FS_BASE:               *out = v->guest_fs_base; return true;
        case VMCS_GUEST_GS_BASE:               *out = v->guest_gs_base; return true;
        case VMCS_GUEST_LDTR_BASE:             *out = v->guest_ldtr_base; return true;
        case VMCS_GUEST_TR_BASE:               *out = v->guest_tr_base; return true;
        case VMCS_GUEST_GDTR_BASE:             *out = v->guest_gdtr_base; return true;
        case VMCS_GUEST_IDTR_BASE:             *out = v->guest_idtr_base; return true;
        case VMCS_GUEST_DR7:                   *out = v->guest_dr7; return true;
        case VMCS_GUEST_RSP:                   *out = v->guest_rsp; return true;
        case VMCS_GUEST_RIP:                   *out = v->guest_rip; return true;
        case VMCS_GUEST_RFLAGS:                *out = v->guest_rflags; return true;
        case VMCS_GUEST_PENDING_DBG_EXCEPTIONS:*out = v->guest_pending_dbg; return true;
        case VMCS_GUEST_SYSENTER_ESP:          *out = v->guest_sysenter_esp; return true;
        case VMCS_GUEST_SYSENTER_EIP:          *out = v->guest_sysenter_eip; return true;
        case VMCS_HOST_CR0:                    *out = v->host_cr0; return true;
        case VMCS_HOST_CR3:                    *out = v->host_cr3; return true;
        case VMCS_HOST_CR4:                    *out = v->host_cr4; return true;
        case VMCS_HOST_FS_BASE:                *out = v->host_fs_base; return true;
        case VMCS_HOST_GS_BASE:                *out = v->host_gs_base; return true;
        case VMCS_HOST_TR_BASE:                *out = v->host_tr_base; return true;
        case VMCS_HOST_GDTR_BASE:              *out = v->host_gdtr_base; return true;
        case VMCS_HOST_IDTR_BASE:              *out = v->host_idtr_base; return true;
        case VMCS_HOST_IA32_SYSENTER_ESP:      *out = v->host_sysenter_esp; return true;
        case VMCS_HOST_IA32_SYSENTER_EIP:      *out = v->host_sysenter_eip; return true;
        case VMCS_HOST_RSP:                    *out = v->host_rsp; return true;
        case VMCS_HOST_RIP:                    *out = v->host_rip; return true;
        default: return false;
    }
}

static bool vmcs12_write_field(VMCS12_PAGE *v, uint32_t field, uint64_t val) {
    switch (field) {
        case VMCS_VPID:                        v->vpid = (uint16_t)val; return true;
        case VMCS_GUEST_ES_SELECTOR:           v->guest_es_sel = (uint16_t)val; return true;
        case VMCS_GUEST_CS_SELECTOR:           v->guest_cs_sel = (uint16_t)val; return true;
        case VMCS_GUEST_SS_SELECTOR:           v->guest_ss_sel = (uint16_t)val; return true;
        case VMCS_GUEST_DS_SELECTOR:           v->guest_ds_sel = (uint16_t)val; return true;
        case VMCS_GUEST_FS_SELECTOR:           v->guest_fs_sel = (uint16_t)val; return true;
        case VMCS_GUEST_GS_SELECTOR:           v->guest_gs_sel = (uint16_t)val; return true;
        case VMCS_GUEST_LDTR_SELECTOR:         v->guest_ldtr_sel = (uint16_t)val; return true;
        case VMCS_GUEST_TR_SELECTOR:           v->guest_tr_sel = (uint16_t)val; return true;
        case VMCS_GUEST_INTR_STATUS:           v->guest_intr_status = (uint16_t)val; return true;
        case VMCS_HOST_ES_SELECTOR:            v->host_es_sel = (uint16_t)val; return true;
        case VMCS_HOST_CS_SELECTOR:            v->host_cs_sel = (uint16_t)val; return true;
        case VMCS_HOST_SS_SELECTOR:            v->host_ss_sel = (uint16_t)val; return true;
        case VMCS_HOST_DS_SELECTOR:            v->host_ds_sel = (uint16_t)val; return true;
        case VMCS_HOST_FS_SELECTOR:            v->host_fs_sel = (uint16_t)val; return true;
        case VMCS_HOST_GS_SELECTOR:            v->host_gs_sel = (uint16_t)val; return true;
        case VMCS_HOST_TR_SELECTOR:            v->host_tr_sel = (uint16_t)val; return true;

        case VMCS_PIN_BASED_VM_EXEC_CONTROL:   v->pin_based_ctl = (uint32_t)val; return true;
        case VMCS_CPU_BASED_VM_EXEC_CONTROL:   v->cpu_based_ctl = (uint32_t)val; return true;
        case VMCS_EXCEPTION_BITMAP:            v->exception_bitmap = (uint32_t)val; return true;
        case VMCS_PAGE_FAULT_ERROR_CODE_MASK:  v->pf_err_mask = (uint32_t)val; return true;
        case VMCS_PAGE_FAULT_ERROR_CODE_MATCH: v->pf_err_match = (uint32_t)val; return true;
        case VMCS_CR3_TARGET_COUNT:            v->cr3_target_count = (uint32_t)val; return true;
        case VMCS_VM_EXIT_CONTROLS:            v->vm_exit_ctl = (uint32_t)val; return true;
        case VMCS_VM_EXIT_MSR_STORE_COUNT:     v->vm_exit_msr_store_cnt = (uint32_t)val; return true;
        case VMCS_VM_EXIT_MSR_LOAD_COUNT:      v->vm_exit_msr_load_cnt = (uint32_t)val; return true;
        case VMCS_VM_ENTRY_CONTROLS:           v->vm_entry_ctl = (uint32_t)val; return true;
        case VMCS_VM_ENTRY_MSR_LOAD_COUNT:     v->vm_entry_msr_load_cnt = (uint32_t)val; return true;
        case VMCS_VM_ENTRY_INTR_INFO_FIELD:    v->vm_entry_intr_info = (uint32_t)val; return true;
        case VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE:v->vm_entry_exc_err = (uint32_t)val; return true;
        case VMCS_VM_ENTRY_INSTRUCTION_LEN:    v->vm_entry_insn_len = (uint32_t)val; return true;
        case VMCS_TPR_THRESHOLD:               v->tpr_threshold = (uint32_t)val; return true;
        case VMCS_SECONDARY_VM_EXEC_CONTROL:   v->secondary_ctl = (uint32_t)val; return true;

        case VMCS_GUEST_ES_LIMIT:              v->guest_es_limit = (uint32_t)val; return true;
        case VMCS_GUEST_CS_LIMIT:              v->guest_cs_limit = (uint32_t)val; return true;
        case VMCS_GUEST_SS_LIMIT:              v->guest_ss_limit = (uint32_t)val; return true;
        case VMCS_GUEST_DS_LIMIT:              v->guest_ds_limit = (uint32_t)val; return true;
        case VMCS_GUEST_FS_LIMIT:              v->guest_fs_limit = (uint32_t)val; return true;
        case VMCS_GUEST_GS_LIMIT:              v->guest_gs_limit = (uint32_t)val; return true;
        case VMCS_GUEST_LDTR_LIMIT:            v->guest_ldtr_limit = (uint32_t)val; return true;
        case VMCS_GUEST_TR_LIMIT:              v->guest_tr_limit = (uint32_t)val; return true;
        case VMCS_GUEST_GDTR_LIMIT:            v->guest_gdtr_limit = (uint32_t)val; return true;
        case VMCS_GUEST_IDTR_LIMIT:            v->guest_idtr_limit = (uint32_t)val; return true;
        case VMCS_GUEST_ES_AR_BYTES:           v->guest_es_ar = (uint32_t)val; return true;
        case VMCS_GUEST_CS_AR_BYTES:           v->guest_cs_ar = (uint32_t)val; return true;
        case VMCS_GUEST_SS_AR_BYTES:           v->guest_ss_ar = (uint32_t)val; return true;
        case VMCS_GUEST_DS_AR_BYTES:           v->guest_ds_ar = (uint32_t)val; return true;
        case VMCS_GUEST_FS_AR_BYTES:           v->guest_fs_ar = (uint32_t)val; return true;
        case VMCS_GUEST_GS_AR_BYTES:           v->guest_gs_ar = (uint32_t)val; return true;
        case VMCS_GUEST_LDTR_AR_BYTES:         v->guest_ldtr_ar = (uint32_t)val; return true;
        case VMCS_GUEST_TR_AR_BYTES:           v->guest_tr_ar = (uint32_t)val; return true;
        case VMCS_GUEST_INTERRUPTIBILITY_INFO: v->guest_intr_info = (uint32_t)val; return true;
        case VMCS_GUEST_ACTIVITY_STATE:        v->guest_activity_state = (uint32_t)val; return true;
        case VMCS_GUEST_SMBASE:                v->guest_smbase = (uint32_t)val; return true;
        case VMCS_GUEST_SYSENTER_CS:           v->guest_sysenter_cs = (uint32_t)val; return true;
        case VMCS_GUEST_PREEMPTION_TIMER_VALUE:v->guest_preempt_timer = (uint32_t)val; return true;
        case VMCS_HOST_IA32_SYSENTER_CS:       v->host_sysenter_cs = (uint32_t)val; return true;

        case VMCS_IO_BITMAP_A:                 v->io_bitmap_a = val; return true;
        case VMCS_IO_BITMAP_B:                 v->io_bitmap_b = val; return true;
        case VMCS_MSR_BITMAP:                  v->msr_bitmap = val; return true;
        case VMCS_VM_EXIT_MSR_STORE_ADDR:      v->exit_msr_store_addr = val; return true;
        case VMCS_VM_EXIT_MSR_LOAD_ADDR:       v->exit_msr_load_addr = val; return true;
        case VMCS_VM_ENTRY_MSR_LOAD_ADDR:      v->entry_msr_load_addr = val; return true;
        case VMCS_EXECUTIVE_VMCS_PTR:          v->executive_vmcs_ptr = val; return true;
        case VMCS_TSC_OFFSET:                  v->tsc_offset = val; return true;
        case VMCS_APIC_ACCESS_ADDR:            v->apic_access_addr = val; return true;
        case VMCS_EPT_POINTER:                 v->ept_pointer = val; return true;
        case VMCS_VMCS_LINK_POINTER:           v->vmcs_link_ptr = val; return true;
        case VMCS_GUEST_IA32_DEBUGCTL:         v->guest_debugctl = val; return true;
        case VMCS_GUEST_IA32_PAT:              v->guest_pat = val; return true;
        case VMCS_GUEST_IA32_EFER:             v->guest_efer = val; return true;
        case VMCS_GUEST_IA32_PERF_GLOBAL_CTRL: v->guest_perf_global_ctrl = val; return true;
        case VMCS_HOST_IA32_PAT:               v->host_pat = val; return true;
        case VMCS_HOST_IA32_EFER:              v->host_efer = val; return true;
        case VMCS_HOST_IA32_PERF_GLOBAL_CTRL:  v->host_perf_global_ctrl = val; return true;

        case VMCS_CR0_GUEST_HOST_MASK:         v->cr0_mask = val; return true;
        case VMCS_CR4_GUEST_HOST_MASK:         v->cr4_mask = val; return true;
        case VMCS_CR0_READ_SHADOW:             v->cr0_shadow = val; return true;
        case VMCS_CR4_READ_SHADOW:             v->cr4_shadow = val; return true;
        case VMCS_CR3_TARGET_VALUE0:           v->cr3_target_val[0] = val; return true;
        case VMCS_CR3_TARGET_VALUE1:           v->cr3_target_val[1] = val; return true;
        case VMCS_CR3_TARGET_VALUE2:           v->cr3_target_val[2] = val; return true;
        case VMCS_CR3_TARGET_VALUE3:           v->cr3_target_val[3] = val; return true;
        case VMCS_GUEST_CR0:                   v->guest_cr0 = val; return true;
        case VMCS_GUEST_CR3:                   v->guest_cr3 = val; return true;
        case VMCS_GUEST_CR4:                   v->guest_cr4 = val; return true;
        case VMCS_GUEST_ES_BASE:               v->guest_es_base = val; return true;
        case VMCS_GUEST_CS_BASE:               v->guest_cs_base = val; return true;
        case VMCS_GUEST_SS_BASE:               v->guest_ss_base = val; return true;
        case VMCS_GUEST_DS_BASE:               v->guest_ds_base = val; return true;
        case VMCS_GUEST_FS_BASE:               v->guest_fs_base = val; return true;
        case VMCS_GUEST_GS_BASE:               v->guest_gs_base = val; return true;
        case VMCS_GUEST_LDTR_BASE:             v->guest_ldtr_base = val; return true;
        case VMCS_GUEST_TR_BASE:               v->guest_tr_base = val; return true;
        case VMCS_GUEST_GDTR_BASE:             v->guest_gdtr_base = val; return true;
        case VMCS_GUEST_IDTR_BASE:             v->guest_idtr_base = val; return true;
        case VMCS_GUEST_DR7:                   v->guest_dr7 = val; return true;
        case VMCS_GUEST_RSP:                   v->guest_rsp = val; return true;
        case VMCS_GUEST_RIP:                   v->guest_rip = val; return true;
        case VMCS_GUEST_RFLAGS:                v->guest_rflags = val; return true;
        case VMCS_GUEST_PENDING_DBG_EXCEPTIONS:v->guest_pending_dbg = val; return true;
        case VMCS_GUEST_SYSENTER_ESP:          v->guest_sysenter_esp = val; return true;
        case VMCS_GUEST_SYSENTER_EIP:          v->guest_sysenter_eip = val; return true;
        case VMCS_HOST_CR0:                    v->host_cr0 = val; return true;
        case VMCS_HOST_CR3:                    v->host_cr3 = val; return true;
        case VMCS_HOST_CR4:                    v->host_cr4 = val; return true;
        case VMCS_HOST_FS_BASE:                v->host_fs_base = val; return true;
        case VMCS_HOST_GS_BASE:                v->host_gs_base = val; return true;
        case VMCS_HOST_TR_BASE:                v->host_tr_base = val; return true;
        case VMCS_HOST_GDTR_BASE:              v->host_gdtr_base = val; return true;
        case VMCS_HOST_IDTR_BASE:              v->host_idtr_base = val; return true;
        case VMCS_HOST_IA32_SYSENTER_ESP:      v->host_sysenter_esp = val; return true;
        case VMCS_HOST_IA32_SYSENTER_EIP:      v->host_sysenter_eip = val; return true;
        case VMCS_HOST_RSP:                    v->host_rsp = val; return true;
        case VMCS_HOST_RIP:                    v->host_rip = val; return true;
        default: return false;
    }
}

/* ---------- Virtual VMX Capability MSRs ---------- */

bool nested_read_vmx_msr(HV_VCPU *vcpu, uint32_t msr, uint64_t *val_out) {
    HV_GLOBAL *hv = vcpu->hv;
    if (!hv->nested_enabled) return false;

    if (msr == MSR_IA32_FEATURE_CONTROL) {
        *val_out = FEAT_CTRL_LOCK | FEAT_CTRL_VMX_OUTSIDE_SMX;
        return true;
    }
    if (msr < MSR_IA32_VMX_BASIC || msr > MSR_IA32_VMX_PROCBASED_CTLS3) {
        return false;
    }

    uint64_t hw = 0;
    if (msr == MSR_IA32_VMX_PROCBASED_CTLS3) {
        uint32_t proc_hi = (uint32_t)(rdmsr(MSR_IA32_VMX_PROCBASED_CTLS) >> 32);
        hw = (proc_hi & (1U << 17)) ? rdmsr(MSR_IA32_VMX_PROCBASED_CTLS3) : 0;
    } else {
        hw = rdmsr(msr);
    }

    switch (msr) {
        case MSR_IA32_VMX_BASIC:
            /* Report rev_id matching silicon, 4KB VMCS size, WB memory type (6), TRUE ctls. */
            *val_out = (hw & 0x7FFFFFFFULL) | (4096ULL << 32) | (6ULL << 50) | VMX_BASIC_TRUE_CTLS;
            return true;
        case MSR_IA32_VMX_PINBASED_CTLS:
        case MSR_IA32_VMX_TRUE_PINBASED_CTLS:
        case MSR_IA32_VMX_PROCBASED_CTLS:
        case MSR_IA32_VMX_TRUE_PROCBASED_CTLS:
        case MSR_IA32_VMX_EXIT_CTLS:
        case MSR_IA32_VMX_TRUE_EXIT_CTLS:
        case MSR_IA32_VMX_ENTRY_CTLS:
        case MSR_IA32_VMX_TRUE_ENTRY_CTLS:
            *val_out = hw;
            return true;
        case MSR_IA32_VMX_PROCBASED_CTLS2: {
            uint32_t allowed1 =
                SECONDARY_ENABLE_EPT | SECONDARY_ENABLE_RDTSCP | SECONDARY_ENABLE_VPID |
                SECONDARY_UNRESTRICTED_GUEST | SECONDARY_ENABLE_INVPCID | SECONDARY_ENABLE_XSAVES;
            uint32_t hw1 = (uint32_t)(hw >> 32);
            *val_out = ((uint64_t)(hw1 & allowed1) << 32);
            return true;
        }
        case MSR_IA32_VMX_EPT_VPID_CAP:
            /* Advertise 4-level walk, WB, 2MB/1GB, INVEPT, INVVPID (no A/D bits for minimal EPT02). */
            *val_out = hw & ~EPT_CAP_AD_BITS;
            return true;
        case MSR_IA32_VMX_VMFUNC:
        case MSR_IA32_VMX_PROCBASED_CTLS3:
            *val_out = 0;
            return true;
        default:
            *val_out = hw;
            return true;
    }
}

bool nested_write_feature_control(HV_VCPU *vcpu, uint64_t val) {
    (void)val;
    if (!vcpu->hv->nested_enabled) return false;
    /* Already locked with VMX_OUTSIDE_SMX=1 -> return false so caller injects #GP(0). */
    return false;
}

/* ---------- Per-vCPU Init & Lazy Shadow EPT02 ---------- */

int nested_init_vcpu(HV_GLOBAL *hv, HV_VCPU *vcpu) {
    HV_NESTED_STATE *n = &vcpu->nested;
    memset(n, 0, sizeof(*n));
    n->msr_bm02_va = (uint8_t *)hv_alloc_pages(hv, 1, &n->msr_bm02_pa);
    n->ept02_pml4_va = (uint64_t *)hv_alloc_pages(hv, 1, &n->ept02_pml4_pa);
    n->ept02_pool_va = (uint8_t *)hv_alloc_pages(hv, EPT02_POOL_PAGES, &n->ept02_pool_pa);
    if (!n->msr_bm02_va || !n->ept02_pml4_va || !n->ept02_pool_va) {
        return -1;
    }
    n->ept02_pool_total = EPT02_POOL_PAGES;
    n->ept02_pool_used = 0;
    n->ept02_eptp = (n->ept02_pml4_pa & ADDR_MASK_4K) | (3ULL << 3) | 6ULL;
    return 0;
}

static void ept02_reset(HV_VCPU *vcpu) {
    HV_NESTED_STATE *n = &vcpu->nested;
    memset(n->ept02_pml4_va, 0, PAGE_SIZE_4K);
    n->ept02_pool_used = 0;
    INVEPT_DESC ed = { n->ept02_eptp, 0 };
    asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
}

static uint64_t *ept02_alloc_page(HV_VCPU *vcpu, uint64_t *pa_out) {
    HV_NESTED_STATE *n = &vcpu->nested;
    if (n->ept02_pool_used >= n->ept02_pool_total) {
        return NULL;
    }
    uint64_t off = (uint64_t)n->ept02_pool_used * PAGE_SIZE_4K;
    n->ept02_pool_used++;
    void *va = n->ept02_pool_va + off;
    memset(va, 0, PAGE_SIZE_4K);
    if (pa_out) *pa_out = n->ept02_pool_pa + off;
    return (uint64_t *)va;
}

static bool walk_ept12(const HV_GLOBAL *hv, uint64_t eptp12, uint64_t gpa_l2,
                       uint64_t *gpa_l1_out, uint64_t *perm_out) {
    uint64_t pml4_pa = eptp12 & ADDR_MASK_4K;
    if (!pml4_pa || pml4_pa >= HOST_IDMAP_LIMIT || gpa_overlaps_l0_private(hv, pml4_pa, PAGE_SIZE_4K)) return false;

    uint64_t perm = EPT_RWX;
    uint64_t pml4e = ((uint64_t *)(uintptr_t)pml4_pa)[(gpa_l2 >> 39) & 0x1FFULL];
    if ((pml4e & EPT_RWX) == 0) return false;
    perm &= pml4e;

    uint64_t pdpt_pa = pml4e & ADDR_MASK_4K;
    if (!pdpt_pa || pdpt_pa >= HOST_IDMAP_LIMIT || gpa_overlaps_l0_private(hv, pdpt_pa, PAGE_SIZE_4K)) return false;
    uint64_t pdpte = ((uint64_t *)(uintptr_t)pdpt_pa)[(gpa_l2 >> 30) & 0x1FFULL];
    if ((pdpte & EPT_RWX) == 0) return false;
    perm &= pdpte;
    if (pdpte & EPT_LARGE_PAGE) {
        *gpa_l1_out = (pdpte & ADDR_MASK_1G) | (gpa_l2 & (PAGE_SIZE_1G - 1ULL));
        *perm_out = perm;
        return true;
    }

    uint64_t pd_pa = pdpte & ADDR_MASK_4K;
    if (!pd_pa || pd_pa >= HOST_IDMAP_LIMIT || gpa_overlaps_l0_private(hv, pd_pa, PAGE_SIZE_4K)) return false;
    uint64_t pde = ((uint64_t *)(uintptr_t)pd_pa)[(gpa_l2 >> 21) & 0x1FFULL];
    if ((pde & EPT_RWX) == 0) return false;
    perm &= pde;
    if (pde & EPT_LARGE_PAGE) {
        *gpa_l1_out = (pde & ADDR_MASK_2M) | (gpa_l2 & (PAGE_SIZE_2M - 1ULL));
        *perm_out = perm;
        return true;
    }

    uint64_t pt_pa = pde & ADDR_MASK_4K;
    if (!pt_pa || pt_pa >= HOST_IDMAP_LIMIT || gpa_overlaps_l0_private(hv, pt_pa, PAGE_SIZE_4K)) return false;
    uint64_t pte = ((uint64_t *)(uintptr_t)pt_pa)[(gpa_l2 >> 12) & 0x1FFULL];
    if ((pte & EPT_RWX) == 0) return false;
    perm &= pte;
    *gpa_l1_out = (pte & ADDR_MASK_4K) | (gpa_l2 & 0xFFFULL);
    *perm_out = perm;
    return true;
}

static bool ept02_map_4k(HV_VCPU *vcpu, uint64_t gpa_l2, uint64_t gpa_l1, uint64_t perm) {
    HV_NESTED_STATE *n = &vcpu->nested;
    uint64_t *table = n->ept02_pml4_va;
    uint32_t shifts[3] = { 39, 30, 21 };

    for (int lvl = 0; lvl < 3; lvl++) {
        uint64_t idx = (gpa_l2 >> shifts[lvl]) & 0x1FFULL;
        if ((table[idx] & EPT_RWX) == 0) {
            uint64_t child_pa = 0;
            uint64_t *child = ept02_alloc_page(vcpu, &child_pa);
            if (!child) return false;
            table[idx] = child_pa | EPT_RWX;
        }
        table = (uint64_t *)(uintptr_t)(table[idx] & ADDR_MASK_4K);
    }

    uint64_t pt_idx = (gpa_l2 >> 12) & 0x1FFULL;
    uint64_t pa_4k = gpa_l1 & ADDR_MASK_4K;
    uint8_t mt = hv_mtrr_type_for_range(&vcpu->hv->mtrr, pa_4k, PAGE_SIZE_4K);
    table[pt_idx] = pa_4k | (perm & EPT_RWX) | ((uint64_t)mt << 3);
    n->ept02_fills++;
    return true;
}

static bool nested_ept02_handle_violation(HV_VCPU *vcpu, VMCS12_PAGE *vmcs12) {
    if (!(vmcs12->secondary_ctl & SECONDARY_ENABLE_EPT)) {
        return false;
    }
    uint64_t gpa_l2 = vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS);
    uint64_t req_perm = vmcs_read(VMCS_EXIT_QUALIFICATION) & EPT_RWX;
    uint64_t gpa_l1 = 0, perm12 = 0;

    if (!walk_ept12(vcpu->hv, vmcs12->ept_pointer, gpa_l2, &gpa_l1, &perm12)) {
        return false;
    }
    if ((perm12 & req_perm) != req_perm) {
        return false;
    }
    if (gpa_overlaps_l0_private(vcpu->hv, gpa_l1 & ADDR_MASK_4K, PAGE_SIZE_4K)) {
        return false;
    }
    if (vcpu->hv->txhc_hidden_in_ept && vcpu->hv->txhc_bar0 != 0 &&
        ranges_overlap(gpa_l1 & ADDR_MASK_4K, PAGE_SIZE_4K, vcpu->hv->txhc_bar0, 0x10000ULL)) {
        return false;
    }
    if (!ept02_map_4k(vcpu, gpa_l2 & ADDR_MASK_4K, gpa_l1, perm12)) {
        ept02_reset(vcpu);
        if (!ept02_map_4k(vcpu, gpa_l2 & ADDR_MASK_4K, gpa_l1, perm12)) {
            return false;
        }
    }
    return true;
}

/* ---------- VMCS02 Prepare / Enter L2 / Reflect L2 -> L1 ---------- */

static void sync_host_state_to_active_vmcs(HV_VCPU *vcpu) {
    HV_GLOBAL *hv = vcpu->hv;
    uint32_t ecx = 0;
    cpuid_ex(1, 0, NULL, NULL, &ecx, NULL);
    bool has_xsave = ((ecx >> 26) & 1U) != 0;
    uint64_t host_cr0 = read_cr0();
    uint64_t host_cr4 = ((read_cr4() | CR4_VMXE | (has_xsave ? CR4_OSXSAVE : 0ULL)) |
                         rdmsr(MSR_IA32_VMX_CR4_FIXED0)) & rdmsr(MSR_IA32_VMX_CR4_FIXED1);
    vmcs_write(VMCS_HOST_CS_SELECTOR, 0x08U);
    vmcs_write(VMCS_HOST_SS_SELECTOR, 0x10U);
    vmcs_write(VMCS_HOST_DS_SELECTOR, 0x10U);
    vmcs_write(VMCS_HOST_ES_SELECTOR, 0x10U);
    vmcs_write(VMCS_HOST_FS_SELECTOR, 0x10U);
    vmcs_write(VMCS_HOST_GS_SELECTOR, 0x10U);
    vmcs_write(VMCS_HOST_TR_SELECTOR, 0x18U);
    vmcs_write(VMCS_HOST_FS_BASE, 0);
    vmcs_write(VMCS_HOST_GS_BASE, (uint64_t)(uintptr_t)vcpu);
    vmcs_write(VMCS_HOST_TR_BASE, (uint64_t)(uintptr_t)&vcpu->host_tss);
    vmcs_write(VMCS_HOST_GDTR_BASE, (uint64_t)(uintptr_t)vcpu->host_gdt);
    vmcs_write(VMCS_HOST_IDTR_BASE, (uint64_t)(uintptr_t)vcpu->host_idt);
    vmcs_write(VMCS_HOST_CR0, host_cr0);
    vmcs_write(VMCS_HOST_CR3, hv->host_cr3_pa);
    vmcs_write(VMCS_HOST_CR4, host_cr4);
    vmcs_write(VMCS_HOST_IA32_PAT, rdmsr(MSR_IA32_PAT));
    vmcs_write(VMCS_HOST_IA32_EFER, rdmsr(MSR_IA32_EFER));
    vmcs_write(VMCS_HOST_IA32_SYSENTER_CS, 0);
    vmcs_write(VMCS_HOST_IA32_SYSENTER_ESP, 0);
    vmcs_write(VMCS_HOST_IA32_SYSENTER_EIP, 0);
    vmcs_write(VMCS_HOST_RSP, vcpu->host_stack_top - 48ULL);
    vmcs_write(VMCS_HOST_RIP, (uint64_t)(uintptr_t)asm_vmx_vmexit_entry);
}

static int nested_enter_l2(HV_VCPU *vcpu, VMCS12_PAGE *vmcs12, bool is_resume) {
    HV_GLOBAL *hv = vcpu->hv;
    HV_NESTED_STATE *n = &vcpu->nested;

    if (!is_resume && vmcs12->launched) {
        vmx_fail_valid(vmcs12, VMERR_VMLAUNCH_NONCLEAR);
        return VMEXIT_RESUME;
    }
    if (is_resume && !vmcs12->launched) {
        vmx_fail_valid(vmcs12, VMERR_VMRESUME_NONLAUNCHED);
        return VMEXIT_RESUME;
    }

    uint64_t l1_pat = vmcs_read(VMCS_GUEST_IA32_PAT);
    uint64_t l1_efer = vmcs_read(VMCS_GUEST_IA32_EFER);

    if (n->last_vmcs12_gpa != n->vmcs12_gpa || n->last_eptp12 != vmcs12->ept_pointer) {
        if (n->vmcs02_launched) {
            asm_vmclear(&vcpu->vmcs02_pa);
        }
        n->vmcs02_launched = 0;
        ept02_reset(vcpu);
        INVVPID_DESC vd = { (uint64_t)(HV_MAX_CPUS + vcpu->cpu_id + 1U), 0 };
        asm_invvpid(INVVPID_TYPE_SINGLE_CONTEXT, &vd);
        n->last_vmcs12_gpa = n->vmcs12_gpa;
        n->last_eptp12 = vmcs12->ept_pointer;
    }

    uint32_t vmcs_rev = (uint32_t)(rdmsr(MSR_IA32_VMX_BASIC) & 0x7FFFFFFFU);
    if (!n->vmcs02_launched) {
        memset(vcpu->vmcs02_va, 0, PAGE_SIZE_4K);
        *(uint32_t *)vcpu->vmcs02_va = vmcs_rev;
        asm_vmclear(&vcpu->vmcs02_pa);
    }

    if (asm_vmptrld(&vcpu->vmcs02_pa) != 0) {
        asm_vmptrld(&vcpu->vmcs01_pa);
        vmx_fail_valid(vmcs12, VMERR_VMPTRLD_INVALID_PA);
        return VMEXIT_RESUME;
    }

    /* 1. L0 Host state */
    sync_host_state_to_active_vmcs(vcpu);

    /* 2. Merged controls (always keep L0 Preemption Timer + EPT + MSR bitmap active!) */
    uint64_t basic = rdmsr(MSR_IA32_VMX_BASIC);
    bool use_true = ((basic & VMX_BASIC_TRUE_CTLS) != 0);

    uint32_t pin02 = adjust_ctl(
        vmcs12->pin_based_ctl | PIN_BASED_PREEMPTION_TIMER |
        PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS));
    if (!(pin02 & PIN_BASED_NMI_EXITING)) {
        pin02 &= ~PIN_BASED_VIRTUAL_NMIS;
    }
    uint32_t proc02 = adjust_ctl(
        vmcs12->cpu_based_ctl | CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_ACTIVATE_SECONDARY,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS));
    uint32_t proc2_02 = adjust_ctl(
        (vmcs12->secondary_ctl & (SECONDARY_ENABLE_RDTSCP | SECONDARY_ENABLE_VPID |
                                  SECONDARY_UNRESTRICTED_GUEST | SECONDARY_ENABLE_INVPCID |
                                  SECONDARY_ENABLE_XSAVES | SECONDARY_ENABLE_USER_WAIT_PAUSE)) |
        SECONDARY_ENABLE_EPT | SECONDARY_ENABLE_VPID,
        rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2));
    uint32_t exit02 = adjust_ctl(
        (vmcs12->vm_exit_ctl & (VM_EXIT_ACK_INTR_ON_EXIT | VM_EXIT_SAVE_DEBUG_CTLS)) |
        VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_SAVE_IA32_PAT | VM_EXIT_LOAD_IA32_PAT |
        VM_EXIT_SAVE_IA32_EFER | VM_EXIT_LOAD_IA32_EFER | VM_EXIT_SAVE_PREEMPTION_TIMER,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS));
    uint32_t entry02 = adjust_ctl(
        vmcs12->vm_entry_ctl | VM_ENTRY_LOAD_IA32_PAT | VM_ENTRY_LOAD_IA32_EFER,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS));

    if (proc02 & CPU_BASED_USE_IO_BITMAPS) {
        if (is_valid_pa_4k(vmcs12->io_bitmap_a) && is_valid_pa_4k(vmcs12->io_bitmap_b) &&
            !gpa_overlaps_l0_private(hv, vmcs12->io_bitmap_a, PAGE_SIZE_4K) &&
            !gpa_overlaps_l0_private(hv, vmcs12->io_bitmap_b, PAGE_SIZE_4K)) {
            vmcs_write(VMCS_IO_BITMAP_A, vmcs12->io_bitmap_a);
            vmcs_write(VMCS_IO_BITMAP_B, vmcs12->io_bitmap_b);
        } else {
            proc02 &= ~CPU_BASED_USE_IO_BITMAPS;
        }
    }

    vmcs_write(VMCS_PIN_BASED_VM_EXEC_CONTROL, pin02);
    vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, proc02);
    vmcs_write(VMCS_SECONDARY_VM_EXEC_CONTROL, proc2_02);
    vmcs_write(VMCS_VM_EXIT_CONTROLS, exit02);
    vmcs_write(VMCS_VM_ENTRY_CONTROLS, entry02);

    vmcs_write(VMCS_EXCEPTION_BITMAP, vmcs12->exception_bitmap);
    vmcs_write(VMCS_PAGE_FAULT_ERROR_CODE_MASK, vmcs12->pf_err_mask);
    vmcs_write(VMCS_PAGE_FAULT_ERROR_CODE_MATCH, vmcs12->pf_err_match);
    vmcs_write(VMCS_CR3_TARGET_COUNT, 0);
    vmcs_write(VMCS_VM_EXIT_MSR_STORE_COUNT, 0);
    vmcs_write(VMCS_VM_EXIT_MSR_LOAD_COUNT, 0);
    vmcs_write(VMCS_VM_ENTRY_MSR_LOAD_COUNT, 0);
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, vmcs12->vm_entry_intr_info);
    vmcs_write(VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE, vmcs12->vm_entry_exc_err);
    vmcs_write(VMCS_VM_ENTRY_INSTRUCTION_LEN, vmcs12->vm_entry_insn_len);

    /* Merged MSR bitmap (L0 intercepts | L1 intercepts) */
    memcpy(n->msr_bm02_va, hv->msr_bitmap_va, PAGE_SIZE_4K);
    if ((vmcs12->cpu_based_ctl & CPU_BASED_USE_MSR_BITMAPS) &&
        is_valid_pa_4k(vmcs12->msr_bitmap) &&
        !gpa_overlaps_l0_private(hv, vmcs12->msr_bitmap, PAGE_SIZE_4K)) {
        const uint8_t *bm1 = (const uint8_t *)(uintptr_t)vmcs12->msr_bitmap;
        for (size_t i = 0; i < PAGE_SIZE_4K; i++) {
            n->msr_bm02_va[i] |= bm1[i];
        }
    }
    vmcs_write(VMCS_MSR_BITMAP, n->msr_bm02_pa);

    /* EPT02 (if L1 uses EPT) or EPT01 directly */
    uint64_t eptp02 = (vmcs12->secondary_ctl & SECONDARY_ENABLE_EPT) ? n->ept02_eptp : hv->eptp;
    vmcs_write(VMCS_EPT_POINTER, eptp02);
    vmcs_write(VMCS_VPID, (uint64_t)(HV_MAX_CPUS + vcpu->cpu_id + 1U));
    vmcs_write(VMCS_TSC_OFFSET, vmcs12->tsc_offset);

    vmcs_write(VMCS_CR0_GUEST_HOST_MASK, vmcs12->cr0_mask);
    vmcs_write(VMCS_CR0_READ_SHADOW, vmcs12->cr0_shadow);
    vmcs_write(VMCS_CR4_GUEST_HOST_MASK, vmcs12->cr4_mask | CR4_VMXE);
    vmcs_write(VMCS_CR4_READ_SHADOW, vmcs12->cr4_shadow & ~CR4_VMXE);

    /* 3. L2 Guest state from VMCS12 */
    vmcs_write(VMCS_VMCS_LINK_POINTER, 0xFFFFFFFFFFFFFFFFULL);
    vmcs_write(VMCS_GUEST_ES_SELECTOR, vmcs12->guest_es_sel);
    vmcs_write(VMCS_GUEST_CS_SELECTOR, vmcs12->guest_cs_sel);
    vmcs_write(VMCS_GUEST_SS_SELECTOR, vmcs12->guest_ss_sel);
    vmcs_write(VMCS_GUEST_DS_SELECTOR, vmcs12->guest_ds_sel);
    vmcs_write(VMCS_GUEST_FS_SELECTOR, vmcs12->guest_fs_sel);
    vmcs_write(VMCS_GUEST_GS_SELECTOR, vmcs12->guest_gs_sel);
    vmcs_write(VMCS_GUEST_LDTR_SELECTOR, vmcs12->guest_ldtr_sel);
    vmcs_write(VMCS_GUEST_TR_SELECTOR, vmcs12->guest_tr_sel);

    vmcs_write(VMCS_GUEST_ES_LIMIT, vmcs12->guest_es_limit);
    vmcs_write(VMCS_GUEST_CS_LIMIT, vmcs12->guest_cs_limit);
    vmcs_write(VMCS_GUEST_SS_LIMIT, vmcs12->guest_ss_limit);
    vmcs_write(VMCS_GUEST_DS_LIMIT, vmcs12->guest_ds_limit);
    vmcs_write(VMCS_GUEST_FS_LIMIT, vmcs12->guest_fs_limit);
    vmcs_write(VMCS_GUEST_GS_LIMIT, vmcs12->guest_gs_limit);
    vmcs_write(VMCS_GUEST_LDTR_LIMIT, vmcs12->guest_ldtr_limit);
    vmcs_write(VMCS_GUEST_TR_LIMIT, vmcs12->guest_tr_limit);
    vmcs_write(VMCS_GUEST_GDTR_LIMIT, vmcs12->guest_gdtr_limit);
    vmcs_write(VMCS_GUEST_IDTR_LIMIT, vmcs12->guest_idtr_limit);

    vmcs_write(VMCS_GUEST_ES_AR_BYTES, vmcs12->guest_es_ar);
    vmcs_write(VMCS_GUEST_CS_AR_BYTES, vmcs12->guest_cs_ar);
    vmcs_write(VMCS_GUEST_SS_AR_BYTES, vmcs12->guest_ss_ar);
    vmcs_write(VMCS_GUEST_DS_AR_BYTES, vmcs12->guest_ds_ar);
    vmcs_write(VMCS_GUEST_FS_AR_BYTES, vmcs12->guest_fs_ar);
    vmcs_write(VMCS_GUEST_GS_AR_BYTES, vmcs12->guest_gs_ar);
    vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, vmcs12->guest_ldtr_ar);
    vmcs_write(VMCS_GUEST_TR_AR_BYTES, vmcs12->guest_tr_ar);

    vmcs_write(VMCS_GUEST_ES_BASE, vmcs12->guest_es_base);
    vmcs_write(VMCS_GUEST_CS_BASE, vmcs12->guest_cs_base);
    vmcs_write(VMCS_GUEST_SS_BASE, vmcs12->guest_ss_base);
    vmcs_write(VMCS_GUEST_DS_BASE, vmcs12->guest_ds_base);
    vmcs_write(VMCS_GUEST_FS_BASE, vmcs12->guest_fs_base);
    vmcs_write(VMCS_GUEST_GS_BASE, vmcs12->guest_gs_base);
    vmcs_write(VMCS_GUEST_LDTR_BASE, vmcs12->guest_ldtr_base);
    vmcs_write(VMCS_GUEST_TR_BASE, vmcs12->guest_tr_base);
    vmcs_write(VMCS_GUEST_GDTR_BASE, vmcs12->guest_gdtr_base);
    vmcs_write(VMCS_GUEST_IDTR_BASE, vmcs12->guest_idtr_base);

    uint64_t cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
    uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
    if (proc2_02 & SECONDARY_UNRESTRICTED_GUEST) {
        cr0_fixed0 &= ~(CR0_PE | CR0_PG);
    }
    uint64_t l2_cr0 = (vmcs12->guest_cr0 | cr0_fixed0) & cr0_fixed1;
    uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
    uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);
    uint64_t l2_cr4 = ((vmcs12->guest_cr4 | CR4_VMXE) | cr4_fixed0) & cr4_fixed1;

    uint64_t l2_pat = ((vmcs12->vm_entry_ctl & VM_ENTRY_LOAD_IA32_PAT) || vmcs12->guest_pat != 0)
                      ? vmcs12->guest_pat : l1_pat;
    uint64_t l2_efer = ((vmcs12->vm_entry_ctl & VM_ENTRY_LOAD_IA32_EFER) || vmcs12->guest_efer != 0)
                       ? vmcs12->guest_efer : l1_efer;
    if (entry02 & VM_ENTRY_IA32E_MODE) {
        l2_efer |= (EFER_LME | EFER_LMA);
    } else {
        l2_efer &= ~(EFER_LME | EFER_LMA);
    }

    vmcs_write(VMCS_GUEST_CR0, l2_cr0);
    vmcs_write(VMCS_GUEST_CR3, vmcs12->guest_cr3);
    vmcs_write(VMCS_GUEST_CR4, l2_cr4);
    vmcs_write(VMCS_GUEST_DR7, vmcs12->guest_dr7);
    vmcs_write(VMCS_GUEST_RSP, vmcs12->guest_rsp);
    vmcs_write(VMCS_GUEST_RIP, vmcs12->guest_rip);
    vmcs_write(VMCS_GUEST_RFLAGS, vmcs12->guest_rflags | 0x2ULL);
    vmcs_write(VMCS_GUEST_IA32_DEBUGCTL, vmcs12->guest_debugctl);
    vmcs_write(VMCS_GUEST_IA32_PAT, l2_pat);
    vmcs_write(VMCS_GUEST_IA32_EFER, l2_efer);
    vmcs_write(VMCS_GUEST_SYSENTER_CS, vmcs12->guest_sysenter_cs);
    vmcs_write(VMCS_GUEST_SYSENTER_ESP, vmcs12->guest_sysenter_esp);
    vmcs_write(VMCS_GUEST_SYSENTER_EIP, vmcs12->guest_sysenter_eip);
    vmcs_write(VMCS_GUEST_INTERRUPTIBILITY_INFO, vmcs12->guest_intr_info);
    vmcs_write(VMCS_GUEST_ACTIVITY_STATE, vmcs12->guest_activity_state);
    vmcs_write(VMCS_GUEST_PENDING_DBG_EXCEPTIONS, vmcs12->guest_pending_dbg);
    vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);

    n->in_l2 = 1;
    n->nested_entries++;
    vmcs12->launched = 1;

    if (!n->vmcs02_launched) {
        n->vmcs02_launched = 1;
        return VMEXIT_LAUNCH_L2;
    }
    return VMEXIT_RESUME;
}

void hv_nested_vmlaunch_fail(HV_VCPU *vcpu, GUEST_REGS *regs) {
    (void)regs;
    uint32_t err = (uint32_t)vmcs_read(VMCS_VM_INSTRUCTION_ERROR);
    vcpu->nested.vmcs02_launched = 0;
    vcpu->nested.in_l2 = 0;
    asm_vmptrld(&vcpu->vmcs01_pa);
    VMCS12_PAGE *vmcs12 = get_active_vmcs12(vcpu);
    if (vmcs12) {
        vmcs12->launched = 0;
    }
    vmx_fail_valid(vmcs12, err ? err : VMERR_VMPTRLD_INVALID_PA);
}

int hv_vmresume_fail_check(HV_VCPU *vcpu, GUEST_REGS *regs) {
    if (vcpu && vcpu->nested.in_l2) {
        hv_nested_vmlaunch_fail(vcpu, regs);
        return 1;
    }
    hv_vmresume_fail(vcpu);
    return 0;
}

static int nested_reflect_exit_to_l1(HV_VCPU *vcpu, VMCS12_PAGE *vmcs12, uint32_t reason) {
    /* 1. Save L2 exit info & Guest state back into VMCS12 */
    vmcs12->exit_reason = reason;
    vmcs12->exit_intr_info = (uint32_t)vmcs_read(VMCS_VM_EXIT_INTR_INFO);
    vmcs12->exit_intr_err = (uint32_t)vmcs_read(VMCS_VM_EXIT_INTR_ERR_CODE);
    vmcs12->idt_vec_info = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_INFO);
    vmcs12->idt_vec_err = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_ERR_CODE);
    vmcs12->exit_insn_len = (uint32_t)vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN);
    vmcs12->exit_insn_info = (uint32_t)vmcs_read(VMCS_VM_EXIT_INSTRUCTION_INFO);
    vmcs12->exit_qual = vmcs_read(VMCS_EXIT_QUALIFICATION);
    vmcs12->guest_phys_addr = vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS);
    vmcs12->guest_linear_addr = vmcs_read(VMCS_GUEST_LINEAR_ADDRESS);

    vmcs12->guest_es_sel = (uint16_t)vmcs_read(VMCS_GUEST_ES_SELECTOR);
    vmcs12->guest_cs_sel = (uint16_t)vmcs_read(VMCS_GUEST_CS_SELECTOR);
    vmcs12->guest_ss_sel = (uint16_t)vmcs_read(VMCS_GUEST_SS_SELECTOR);
    vmcs12->guest_ds_sel = (uint16_t)vmcs_read(VMCS_GUEST_DS_SELECTOR);
    vmcs12->guest_fs_sel = (uint16_t)vmcs_read(VMCS_GUEST_FS_SELECTOR);
    vmcs12->guest_gs_sel = (uint16_t)vmcs_read(VMCS_GUEST_GS_SELECTOR);
    vmcs12->guest_ldtr_sel = (uint16_t)vmcs_read(VMCS_GUEST_LDTR_SELECTOR);
    vmcs12->guest_tr_sel = (uint16_t)vmcs_read(VMCS_GUEST_TR_SELECTOR);
    vmcs12->guest_cr0 = vmcs_read(VMCS_GUEST_CR0);
    vmcs12->guest_cr3 = vmcs_read(VMCS_GUEST_CR3);
    vmcs12->guest_cr4 = vmcs_read(VMCS_GUEST_CR4) & ~CR4_VMXE;
    vmcs12->guest_dr7 = vmcs_read(VMCS_GUEST_DR7);
    vmcs12->guest_rsp = vmcs_read(VMCS_GUEST_RSP);
    vmcs12->guest_rip = vmcs_read(VMCS_GUEST_RIP);
    vmcs12->guest_rflags = vmcs_read(VMCS_GUEST_RFLAGS);
    vmcs12->guest_pat = vmcs_read(VMCS_GUEST_IA32_PAT);
    vmcs12->guest_efer = vmcs_read(VMCS_GUEST_IA32_EFER);
    vmcs12->guest_fs_base = vmcs_read(VMCS_GUEST_FS_BASE);
    vmcs12->guest_gs_base = vmcs_read(VMCS_GUEST_GS_BASE);
    vmcs12->guest_gdtr_base = vmcs_read(VMCS_GUEST_GDTR_BASE);
    vmcs12->guest_idtr_base = vmcs_read(VMCS_GUEST_IDTR_BASE);
    vmcs12->guest_gdtr_limit = (uint32_t)vmcs_read(VMCS_GUEST_GDTR_LIMIT);
    vmcs12->guest_idtr_limit = (uint32_t)vmcs_read(VMCS_GUEST_IDTR_LIMIT);
    vmcs12->guest_intr_info = (uint32_t)vmcs_read(VMCS_GUEST_INTERRUPTIBILITY_INFO);
    vmcs12->guest_activity_state = (uint32_t)vmcs_read(VMCS_GUEST_ACTIVITY_STATE);
    vmcs12->vm_entry_intr_info = 0;

    /* 2. Switch back to VMCS01 and load L1's Host state into VMCS01 Guest state */
    asm_vmptrld(&vcpu->vmcs01_pa);
    vcpu->nested.in_l2 = 0;
    vcpu->nested.nested_exits++;

    uint64_t cr0_fixed0 = rdmsr(MSR_IA32_VMX_CR0_FIXED0);
    uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
    uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
    uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);

    uint64_t host_cr0 = (vmcs12->host_cr0 | cr0_fixed0) & cr0_fixed1;
    uint64_t host_cr4 = ((vmcs12->host_cr4 | CR4_VMXE) | cr4_fixed0) & cr4_fixed1;
    bool host_64 = (vmcs12->vm_exit_ctl & VM_EXIT_HOST_ADDR_SPACE_SIZE) != 0;

    uint16_t h_cs = vmcs12->host_cs_sel & ~7U;
    uint16_t h_ss = vmcs12->host_ss_sel & ~7U;
    uint16_t h_ds = vmcs12->host_ds_sel & ~7U;
    uint16_t h_es = vmcs12->host_es_sel & ~7U;
    uint16_t h_fs = vmcs12->host_fs_sel & ~7U;
    uint16_t h_gs = vmcs12->host_gs_sel & ~7U;
    uint16_t h_tr = vmcs12->host_tr_sel & ~7U;

    vmcs_write(VMCS_GUEST_CR0, host_cr0);
    vmcs_write(VMCS_GUEST_CR3, vmcs12->host_cr3);
    vmcs_write(VMCS_GUEST_CR4, host_cr4);
    vmcs_write(VMCS_CR4_READ_SHADOW, vmcs12->host_cr4 | (vcpu->nested.l1_cr4_vmxe ? CR4_VMXE : 0ULL));
    vmcs_write(VMCS_GUEST_DR7, 0x400ULL);
    vmcs_write(VMCS_GUEST_RSP, vmcs12->host_rsp);
    vmcs_write(VMCS_GUEST_RIP, vmcs12->host_rip);
    vmcs_write(VMCS_GUEST_RFLAGS, 0x2ULL);

    /* Restore host segment descriptors per Intel SDM 28.5.2 */
    vmcs_write(VMCS_GUEST_CS_SELECTOR, h_cs);
    vmcs_write(VMCS_GUEST_CS_BASE, 0);
    vmcs_write(VMCS_GUEST_CS_LIMIT, 0xFFFFFFFFU);
    vmcs_write(VMCS_GUEST_CS_AR_BYTES, host_64 ? 0xA09BU : 0xC09BU);

    vmcs_write(VMCS_GUEST_SS_SELECTOR, h_ss);
    vmcs_write(VMCS_GUEST_SS_BASE, 0);
    vmcs_write(VMCS_GUEST_SS_LIMIT, 0xFFFFFFFFU);
    vmcs_write(VMCS_GUEST_SS_AR_BYTES, 0xC093U);

    vmcs_write(VMCS_GUEST_DS_SELECTOR, h_ds);
    vmcs_write(VMCS_GUEST_DS_BASE, 0);
    vmcs_write(VMCS_GUEST_DS_LIMIT, h_ds ? 0xFFFFFFFFU : 0U);
    vmcs_write(VMCS_GUEST_DS_AR_BYTES, h_ds ? 0xC093U : 0x10000U);

    vmcs_write(VMCS_GUEST_ES_SELECTOR, h_es);
    vmcs_write(VMCS_GUEST_ES_BASE, 0);
    vmcs_write(VMCS_GUEST_ES_LIMIT, h_es ? 0xFFFFFFFFU : 0U);
    vmcs_write(VMCS_GUEST_ES_AR_BYTES, h_es ? 0xC093U : 0x10000U);

    vmcs_write(VMCS_GUEST_FS_SELECTOR, h_fs);
    vmcs_write(VMCS_GUEST_FS_BASE, vmcs12->host_fs_base);
    vmcs_write(VMCS_GUEST_FS_LIMIT, h_fs ? 0xFFFFFFFFU : 0U);
    vmcs_write(VMCS_GUEST_FS_AR_BYTES, h_fs ? 0xC093U : 0x10000U);

    vmcs_write(VMCS_GUEST_GS_SELECTOR, h_gs);
    vmcs_write(VMCS_GUEST_GS_BASE, vmcs12->host_gs_base);
    vmcs_write(VMCS_GUEST_GS_LIMIT, h_gs ? 0xFFFFFFFFU : 0U);
    vmcs_write(VMCS_GUEST_GS_AR_BYTES, h_gs ? 0xC093U : 0x10000U);

    vmcs_write(VMCS_GUEST_TR_SELECTOR, h_tr);
    vmcs_write(VMCS_GUEST_TR_BASE, vmcs12->host_tr_base);
    vmcs_write(VMCS_GUEST_TR_LIMIT, 0x67U);
    vmcs_write(VMCS_GUEST_TR_AR_BYTES, 0x008BU);

    vmcs_write(VMCS_GUEST_LDTR_SELECTOR, 0);
    vmcs_write(VMCS_GUEST_LDTR_BASE, 0);
    vmcs_write(VMCS_GUEST_LDTR_LIMIT, 0);
    vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, 0x10000U);

    vmcs_write(VMCS_GUEST_GDTR_BASE, vmcs12->host_gdtr_base);
    vmcs_write(VMCS_GUEST_IDTR_BASE, vmcs12->host_idtr_base);
    vmcs_write(VMCS_GUEST_GDTR_LIMIT, 0xFFFFU);
    vmcs_write(VMCS_GUEST_IDTR_LIMIT, 0xFFFFU);
    vmcs_write(VMCS_GUEST_SYSENTER_CS, vmcs12->host_sysenter_cs);
    vmcs_write(VMCS_GUEST_SYSENTER_ESP, vmcs12->host_sysenter_esp);
    vmcs_write(VMCS_GUEST_SYSENTER_EIP, vmcs12->host_sysenter_eip);

    if ((vmcs12->vm_exit_ctl & VM_EXIT_LOAD_IA32_PAT) || vmcs12->host_pat != 0) {
        vmcs_write(VMCS_GUEST_IA32_PAT, vmcs12->host_pat);
    }
    uint64_t host_efer = ((vmcs12->vm_exit_ctl & VM_EXIT_LOAD_IA32_EFER) || vmcs12->host_efer != 0)
                         ? vmcs12->host_efer : vmcs_read(VMCS_GUEST_IA32_EFER);
    if (host_64) {
        host_efer |= (EFER_LME | EFER_LMA);
    } else {
        host_efer &= ~(EFER_LME | EFER_LMA);
    }
    vmcs_write(VMCS_GUEST_IA32_EFER, host_efer);

    vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
    vmcs_write(VMCS_GUEST_INTERRUPTIBILITY_INFO, 0);
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, 0);
    vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);

    uint64_t entry01 = vmcs_read(VMCS_VM_ENTRY_CONTROLS);
    if (host_64) {
        entry01 |= VM_ENTRY_IA32E_MODE;
    } else {
        entry01 &= ~(uint64_t)VM_ENTRY_IA32E_MODE;
    }
    vmcs_write(VMCS_VM_ENTRY_CONTROLS, entry01);
    return VMEXIT_RESUME;
}

int nested_handle_l2_exit(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t exit_reason) {
    (void)regs;
    VMCS12_PAGE *vmcs12 = get_active_vmcs12(vcpu);
    if (!vmcs12) {
        asm_vmptrld(&vcpu->vmcs01_pa);
        vcpu->nested.in_l2 = 0;
        return VMEXIT_RESUME;
    }

    if (exit_reason == EXIT_REASON_PREEMPTION_TIMER) {
        vcpu->preempt_exits++;
        vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);
        if (vcpu->dbc_owner) {
            hv_wdt_tick(vcpu->hv);
        }
        /* Invisible to L1/L2 unless L1 itself requested the preemption timer. */
        if (!(vmcs12->pin_based_ctl & PIN_BASED_PREEMPTION_TIMER)) {
            return VMEXIT_RESUME;
        }
        return nested_reflect_exit_to_l1(vcpu, vmcs12, exit_reason);
    }

    if (exit_reason == EXIT_REASON_EXCEPTION_NMI &&
        !(vmcs12->pin_based_ctl & PIN_BASED_NMI_EXITING)) {
        uint32_t info = (uint32_t)vmcs_read(VMCS_VM_EXIT_INTR_INFO);
        if ((info & INTR_INFO_VALID) && (((info >> 8) & 7U) == 2U)) {
            vcpu->host_nmi_pending = 1;
            vcpu->nmi_exits++;
            return VMEXIT_RESUME;
        }
    }

    if (exit_reason == EXIT_REASON_NMI_WINDOW &&
        !(vmcs12->cpu_based_ctl & CPU_BASED_NMI_WINDOW_EXITING)) {
        uint32_t proc_ctl = (uint32_t)vmcs_read(VMCS_CPU_BASED_VM_EXEC_CONTROL);
        vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, proc_ctl & ~CPU_BASED_NMI_WINDOW_EXITING);
        return VMEXIT_RESUME;
    }

    if (exit_reason == EXIT_REASON_EPT_VIOLATION) {
        if (nested_ept02_handle_violation(vcpu, vmcs12)) {
            return VMEXIT_RESUME;
        }
        return nested_reflect_exit_to_l1(vcpu, vmcs12, exit_reason);
    }

    return nested_reflect_exit_to_l1(vcpu, vmcs12, exit_reason);
}

/* ---------- L1 VMX Instruction Emulation ---------- */

int nested_handle_vmx_exit(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t exit_reason) {
    HV_GLOBAL *hv = vcpu->hv;
    if (!hv->nested_enabled) {
        nested_inject_exception(INTR_INFO_VECTOR_UD, false, 0);
        return VMEXIT_RESUME;
    }

    uint64_t insn_info = vmcs_read(VMCS_VM_EXIT_INSTRUCTION_INFO);
    uint64_t exit_qual = vmcs_read(VMCS_EXIT_QUALIFICATION);

    if (exit_reason == EXIT_REASON_VMXON) {
        if (!vcpu->nested.l1_cr4_vmxe) {
            nested_inject_exception(INTR_INFO_VECTOR_UD, false, 0);
            return VMEXIT_RESUME;
        }
        if ((vmcs_read(VMCS_GUEST_CR0) & CR0_PE) &&
            (((vmcs_read(VMCS_GUEST_SS_AR_BYTES) >> 5) & 3U) != 0U)) {
            nested_inject_exception(INTR_INFO_VECTOR_GP, true, 0);
            return VMEXIT_RESUME;
        }
        if (vcpu->nested.vmxon) {
            vmx_fail_valid(get_active_vmcs12(vcpu), VMERR_VMXON_IN_ROOT);
            return VMEXIT_RESUME;
        }
        uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
        uint64_t pa = 0;
        if (!read_guest_va(hv, gva, &pa, sizeof(pa)) || !is_valid_pa_4k(pa) ||
            gpa_overlaps_l0_private(hv, pa, PAGE_SIZE_4K)) {
            vmx_fail_invalid();
            return VMEXIT_RESUME;
        }
        vcpu->nested.vmxon = 1;
        vcpu->nested.vmxon_gpa = pa;
        vcpu->nested.vmcs12_gpa = 0xFFFFFFFFFFFFFFFFULL;
        vmx_succeed();
        return VMEXIT_RESUME;
    }

    if (!vcpu->nested.vmxon) {
        nested_inject_exception(INTR_INFO_VECTOR_UD, false, 0);
        return VMEXIT_RESUME;
    }
    if ((vmcs_read(VMCS_GUEST_CR0) & CR0_PE) &&
        (((vmcs_read(VMCS_GUEST_SS_AR_BYTES) >> 5) & 3U) != 0U)) {
        nested_inject_exception(INTR_INFO_VECTOR_GP, true, 0);
        return VMEXIT_RESUME;
    }

    switch (exit_reason) {
        case EXIT_REASON_VMXOFF:
            asm_vmclear(&vcpu->vmcs02_pa);
            vcpu->nested.vmcs02_launched = 0;
            vcpu->nested.vmxon = 0;
            vcpu->nested.vmxon_gpa = 0;
            vcpu->nested.vmcs12_gpa = 0xFFFFFFFFFFFFFFFFULL;
            ept02_reset(vcpu);
            vmx_succeed();
            return VMEXIT_RESUME;

        case EXIT_REASON_VMCLEAR: {
            uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
            uint64_t pa = 0;
            if (!read_guest_va(hv, gva, &pa, sizeof(pa)) || !is_valid_pa_4k(pa) ||
                gpa_overlaps_l0_private(hv, pa, PAGE_SIZE_4K)) {
                vmx_fail_valid(get_active_vmcs12(vcpu), VMERR_VMCLEAR_INVALID_PA);
                return VMEXIT_RESUME;
            }
            VMCS12_PAGE *p = (VMCS12_PAGE *)(uintptr_t)pa;
            p->launched = 0;
            if (pa == vcpu->nested.vmcs12_gpa) {
                vcpu->nested.vmcs12_gpa = 0xFFFFFFFFFFFFFFFFULL;
            }
            if (pa == vcpu->nested.last_vmcs12_gpa) {
                asm_vmclear(&vcpu->vmcs02_pa);
                vcpu->nested.vmcs02_launched = 0;
                vcpu->nested.last_vmcs12_gpa = 0;
            }
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMPTRLD: {
            uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
            uint64_t pa = 0;
            if (!read_guest_va(hv, gva, &pa, sizeof(pa)) || !is_valid_pa_4k(pa) ||
                pa == vcpu->nested.vmxon_gpa || gpa_overlaps_l0_private(hv, pa, PAGE_SIZE_4K)) {
                vmx_fail_valid(get_active_vmcs12(vcpu), VMERR_VMPTRLD_INVALID_PA);
                return VMEXIT_RESUME;
            }
            VMCS12_PAGE *p = (VMCS12_PAGE *)(uintptr_t)pa;
            if (p->magic != VMCS12_MAGIC) {
                uint32_t rev = p->rev_id;
                memset(p, 0, sizeof(*p));
                p->rev_id = rev;
                p->magic = VMCS12_MAGIC;
                p->vmcs_link_ptr = 0xFFFFFFFFFFFFFFFFULL;
            }
            vcpu->nested.vmcs12_gpa = pa;
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMPTRST: {
            uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
            uint64_t pa = vcpu->nested.vmcs12_gpa;
            if (!write_guest_va(hv, gva, &pa, sizeof(pa))) {
                vmx_fail_invalid();
                return VMEXIT_RESUME;
            }
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMREAD: {
            VMCS12_PAGE *vmcs12 = get_active_vmcs12(vcpu);
            if (!vmcs12) {
                vmx_fail_invalid();
                return VMEXIT_RESUME;
            }
            /* Intel SDM Vol 3C Table 27-13: Reg2 (field encoding) is bits 31:28. */
            uint32_t field = (uint32_t)get_gpr_val(regs, (uint32_t)((insn_info >> 28) & 0xFU));
            uint64_t val = 0;
            if (!vmcs12_read_field(vmcs12, field, &val)) {
                vmx_fail_valid(vmcs12, VMERR_VMREAD_WRITE_UNSUP);
                return VMEXIT_RESUME;
            }
            if ((insn_info >> 10) & 1U) {
                set_gpr_val(regs, (uint32_t)((insn_info >> 3) & 0xFU), val);
            } else {
                uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
                if (!write_guest_va(hv, gva, &val, sizeof(val))) {
                    vmx_fail_invalid();
                    return VMEXIT_RESUME;
                }
            }
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMWRITE: {
            VMCS12_PAGE *vmcs12 = get_active_vmcs12(vcpu);
            if (!vmcs12) {
                vmx_fail_invalid();
                return VMEXIT_RESUME;
            }
            /* Intel SDM Vol 3C Table 27-13: Reg2 (field encoding) is bits 31:28. */
            uint32_t field = (uint32_t)get_gpr_val(regs, (uint32_t)((insn_info >> 28) & 0xFU));
            uint64_t val = 0;
            if ((insn_info >> 10) & 1U) {
                val = get_gpr_val(regs, (uint32_t)((insn_info >> 3) & 0xFU));
            } else {
                uint64_t gva = decode_vmx_mem_gva(regs, insn_info, exit_qual);
                if (!read_guest_va(hv, gva, &val, sizeof(val))) {
                    vmx_fail_invalid();
                    return VMEXIT_RESUME;
                }
            }
            if (!vmcs12_write_field(vmcs12, field, val)) {
                vmx_fail_valid(vmcs12, VMERR_VMREAD_WRITE_UNSUP);
                return VMEXIT_RESUME;
            }
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMLAUNCH:
        case EXIT_REASON_VMRESUME: {
            VMCS12_PAGE *vmcs12 = get_active_vmcs12(vcpu);
            if (!vmcs12) {
                vmx_fail_invalid();
                return VMEXIT_RESUME;
            }
            /* Leave VMCS01 GUEST_RIP on VMLAUNCH/VMRESUME; failure advances once via vmx_fail_valid(). */
            return nested_enter_l2(vcpu, vmcs12, exit_reason == EXIT_REASON_VMRESUME);
        }

        case EXIT_REASON_INVEPT:
            ept02_reset(vcpu);
            vmx_succeed();
            return VMEXIT_RESUME;

        case EXIT_REASON_INVVPID: {
            INVVPID_DESC vd = { 0, 0 };
            asm_invvpid(INVVPID_TYPE_ALL_CONTEXTS, &vd);
            vmx_succeed();
            return VMEXIT_RESUME;
        }

        default:
            nested_inject_exception(INTR_INFO_VECTOR_UD, false, 0);
            return VMEXIT_RESUME;
    }
}
