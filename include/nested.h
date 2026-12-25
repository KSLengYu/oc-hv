/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_NESTED_H
#define OCHV_NESTED_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "vmx.h"

#define VMCS12_MAGIC            0x564D4331325F4F43ULL  /* "OC_21CMV" */
#define EPT02_POOL_PAGES        64U                    /* 256KB per vCPU Shadow EPT02 */

/* VMX instruction error numbers (Intel SDM Vol 3C Table 30-1) */
#define VMERR_VMCLEAR_INVALID_PA      2U
#define VMERR_VMLAUNCH_NONCLEAR       4U
#define VMERR_VMRESUME_NONLAUNCHED    5U
#define VMERR_VMPTRLD_INVALID_PA      9U
#define VMERR_VMREAD_WRITE_UNSUP      12U
#define VMERR_VMXON_IN_ROOT           15U

#pragma pack(push, 1)
typedef struct {
    /* Standard 8-byte VMCS header */
    uint32_t rev_id;
    uint32_t abort_ind;
    uint64_t magic;
    uint32_t launched;
    uint32_t vm_insn_err;

    /* 16-bit Control */
    uint16_t vpid;

    /* 16-bit Guest */
    uint16_t guest_es_sel;
    uint16_t guest_cs_sel;
    uint16_t guest_ss_sel;
    uint16_t guest_ds_sel;
    uint16_t guest_fs_sel;
    uint16_t guest_gs_sel;
    uint16_t guest_ldtr_sel;
    uint16_t guest_tr_sel;
    uint16_t guest_intr_status;

    /* 16-bit Host */
    uint16_t host_es_sel;
    uint16_t host_cs_sel;
    uint16_t host_ss_sel;
    uint16_t host_ds_sel;
    uint16_t host_fs_sel;
    uint16_t host_gs_sel;
    uint16_t host_tr_sel;

    /* 32-bit Control */
    uint32_t pin_based_ctl;
    uint32_t cpu_based_ctl;
    uint32_t exception_bitmap;
    uint32_t pf_err_mask;
    uint32_t pf_err_match;
    uint32_t cr3_target_count;
    uint32_t vm_exit_ctl;
    uint32_t vm_exit_msr_store_cnt;
    uint32_t vm_exit_msr_load_cnt;
    uint32_t vm_entry_ctl;
    uint32_t vm_entry_msr_load_cnt;
    uint32_t vm_entry_intr_info;
    uint32_t vm_entry_exc_err;
    uint32_t vm_entry_insn_len;
    uint32_t tpr_threshold;
    uint32_t secondary_ctl;

    /* 32-bit RO Exit Info */
    uint32_t exit_reason;
    uint32_t exit_intr_info;
    uint32_t exit_intr_err;
    uint32_t idt_vec_info;
    uint32_t idt_vec_err;
    uint32_t exit_insn_len;
    uint32_t exit_insn_info;

    /* 32-bit Guest */
    uint32_t guest_es_limit;
    uint32_t guest_cs_limit;
    uint32_t guest_ss_limit;
    uint32_t guest_ds_limit;
    uint32_t guest_fs_limit;
    uint32_t guest_gs_limit;
    uint32_t guest_ldtr_limit;
    uint32_t guest_tr_limit;
    uint32_t guest_gdtr_limit;
    uint32_t guest_idtr_limit;
    uint32_t guest_es_ar;
    uint32_t guest_cs_ar;
    uint32_t guest_ss_ar;
    uint32_t guest_ds_ar;
    uint32_t guest_fs_ar;
    uint32_t guest_gs_ar;
    uint32_t guest_ldtr_ar;
    uint32_t guest_tr_ar;
    uint32_t guest_intr_info;
    uint32_t guest_activity_state;
    uint32_t guest_smbase;
    uint32_t guest_sysenter_cs;
    uint32_t guest_preempt_timer;

    /* 32-bit Host */
    uint32_t host_sysenter_cs;

    /* 64-bit Control */
    uint64_t io_bitmap_a;
    uint64_t io_bitmap_b;
    uint64_t msr_bitmap;
    uint64_t exit_msr_store_addr;
    uint64_t exit_msr_load_addr;
    uint64_t entry_msr_load_addr;
    uint64_t executive_vmcs_ptr;
    uint64_t tsc_offset;
    uint64_t apic_access_addr;
    uint64_t ept_pointer;

    /* 64-bit RO */
    uint64_t guest_phys_addr;

    /* 64-bit Guest */
    uint64_t vmcs_link_ptr;
    uint64_t guest_debugctl;
    uint64_t guest_pat;
    uint64_t guest_efer;
    uint64_t guest_perf_global_ctrl;

    /* 64-bit Host */
    uint64_t host_pat;
    uint64_t host_efer;
    uint64_t host_perf_global_ctrl;

    /* Natural Control */
    uint64_t cr0_mask;
    uint64_t cr4_mask;
    uint64_t cr0_shadow;
    uint64_t cr4_shadow;
    uint64_t cr3_target_val[4];

    /* Natural RO */
    uint64_t exit_qual;
    uint64_t guest_linear_addr;

    /* Natural Guest */
    uint64_t guest_cr0;
    uint64_t guest_cr3;
    uint64_t guest_cr4;
    uint64_t guest_es_base;
    uint64_t guest_cs_base;
    uint64_t guest_ss_base;
    uint64_t guest_ds_base;
    uint64_t guest_fs_base;
    uint64_t guest_gs_base;
    uint64_t guest_ldtr_base;
    uint64_t guest_tr_base;
    uint64_t guest_gdtr_base;
    uint64_t guest_idtr_base;
    uint64_t guest_dr7;
    uint64_t guest_rsp;
    uint64_t guest_rip;
    uint64_t guest_rflags;
    uint64_t guest_pending_dbg;
    uint64_t guest_sysenter_esp;
    uint64_t guest_sysenter_eip;

    /* Natural Host */
    uint64_t host_cr0;
    uint64_t host_cr3;
    uint64_t host_cr4;
    uint64_t host_fs_base;
    uint64_t host_gs_base;
    uint64_t host_tr_base;
    uint64_t host_gdtr_base;
    uint64_t host_idtr_base;
    uint64_t host_sysenter_esp;
    uint64_t host_sysenter_eip;
    uint64_t host_rsp;
    uint64_t host_rip;
} VMCS12_PAGE;
#pragma pack(pop)

_Static_assert(sizeof(VMCS12_PAGE) <= 4096, "VMCS12_PAGE must fit in one 4KB page");

typedef struct {
    uint8_t   vmxon;
    uint8_t   in_l2;
    uint8_t   vmcs02_launched;
    uint8_t   l1_cr4_vmxe;

    uint64_t  vmxon_gpa;
    uint64_t  vmcs12_gpa;
    uint64_t  last_vmcs12_gpa;
    uint64_t  last_eptp12;

    uint64_t *ept02_pml4_va;
    uint64_t  ept02_pml4_pa;
    uint64_t  ept02_eptp;
    uint8_t  *ept02_pool_va;
    uint64_t  ept02_pool_pa;
    uint32_t  ept02_pool_total;
    uint32_t  ept02_pool_used;

    uint8_t  *msr_bm02_va;
    uint64_t  msr_bm02_pa;

    uint32_t  nested_entries;
    uint32_t  nested_exits;
    uint32_t  ept02_fills;
} HV_NESTED_STATE;

/* Nested L1->L2 self-test assembly helpers (src/hv/vmx_asm.S) */
void asm_l2_test_guest(void);
int  asm_l1_nested_run(uint64_t vmcs12_pa, uint64_t *out_rax, uint64_t *out_exit_reason);

#endif /* OCHV_NESTED_H */
