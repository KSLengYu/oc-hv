/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_HV_H
#define OCHV_HV_H

#include <stdint.h>
#include <stdbool.h>
#include "uefi.h"
#include "arch_x86.h"
#include "vmx.h"
#include "nested.h"
#include "xhci_dbc.h"

#define HV_MAX_CPUS                 32U
#define HV_HOST_STACK_SIZE          16384U
#define HV_PAGE_POOL_PAGES          4096U   /* 16MB pool for Host CR3 + EPT01 + Shadow EPT02 + VMCS */

/* CPUID private signature leaf */
#define OCHV_CPUID_LEAF             0x4F434856U /* "OCHV" */

/* VMCALL hypercalls (RAX = OCHV_HC_MAGIC, RCX = cmd) */
#define OCHV_HC_MAGIC               0x4F434856ULL
#define OCHV_HC_PING                1ULL
#define OCHV_HC_DEVIRT              2ULL
#define OCHV_HC_REBOOT              3ULL
#define OCHV_HC_PROTECT             4ULL
#define OCHV_HC_WDT_ARM             5ULL   /* arg1=timeout_ms, arg2=reset_mode */
#define OCHV_HC_WDT_PET             6ULL
#define OCHV_HC_WDT_DISARM          7ULL
#define OCHV_HC_WDT_STATUS          8ULL

/* Preemption timer tick interval (ms) */
#define HV_PREEMPT_TICK_MS          50U

/* Custom NVRAM GUID for OC-HV runtime switches (7A4F4348-5600-4E56-9100-4F4348560001) */
#define OCHV_NVRAM_GUID \
    { 0x7a4f4348, 0x5600, 0x4e56, { 0x91, 0x00, 0x4f, 0x43, 0x48, 0x56, 0x00, 0x01 } }

/* Target OS detection for OpenCore boot isolation */
#define HV_OS_UNKNOWN               0U
#define HV_OS_MACOS                 1U
#define HV_OS_WINDOWS               2U

/* Preemption timer tick count (~50ms at ~2.88GHz TSC with preempt_rate=7 -> /128) */
#define HV_PREEMPT_TICKS_DEFAULT    1125000U

#define HV_MAX_VAR_MTRRS            16U

typedef struct {
    uint8_t  valid;
    uint64_t base;
    uint64_t mask;
    uint8_t  memtype;
} HV_VAR_MTRR;

typedef struct {
    uint8_t      enabled;
    uint8_t      fixed_enabled;
    uint8_t      default_type;
    uint8_t      var_count;
    uint64_t     phys_mask;
    uint64_t     fix64k;
    uint64_t     fix16k[2];
    uint64_t     fix4k[8];
    HV_VAR_MTRR  var[HV_MAX_VAR_MTRRS];
} HV_MTRR_STATE;

#pragma pack(push, 1)
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;
} HV_TSS64;

typedef struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} HV_IDT_ENTRY;
#pragma pack(pop)

_Static_assert(sizeof(HV_TSS64) == 104, "HV_TSS64 size");
_Static_assert(sizeof(HV_IDT_ENTRY) == 16, "HV_IDT_ENTRY size");

typedef struct _HV_GLOBAL HV_GLOBAL;

typedef struct _HV_VCPU {
    /* Offset 0: accessed by asm_host_nmi_stub via %gs:0 */
    volatile uint8_t host_nmi_pending;
    uint8_t          virtual_nmis_enabled;
    uint8_t          vcpu_pad0[6];
    /* Offset 8: accessed by asm_host_exc_stub via %gs:8 */
    void            *self;

    /* 4KB-aligned hardware regions allocated from HV page pool */
    uint8_t     *vmxon_va;
    uint64_t     vmxon_pa;
    uint8_t     *vmcs01_va;
    uint64_t     vmcs01_pa;
    uint8_t     *vmcs02_va;      /* Reserved for Milestone 3 Nested VT-x */
    uint64_t     vmcs02_pa;
    uint8_t     *host_stack_va;  /* HV_HOST_STACK_SIZE bytes */
    uint64_t     host_stack_top; /* Holds pointer to HV_VCPU right at top-8 */

    /* Per-CPU Host GDT (Null, Code64, Data64, 16B TSS64) + TSS + IDT */
    uint64_t     host_gdt[6];
    HV_TSS64     host_tss;
    HV_IDT_ENTRY host_idt[32];

    HV_GLOBAL   *hv;
    uint32_t     cpu_id;
    uint32_t     apic_id;
    uint32_t     core_type;
    uint8_t      subverted;
    uint8_t      dbc_owner;
    uint8_t      wait_for_sipi;
    uint8_t      triple_faulted;

    uint32_t     last_exit_reason;
    uint64_t     last_rip;
    uint64_t     last_rsp;
    uint64_t     last_cr3;
    uint64_t     last_rflags;
    uint32_t        preempt_exits;
    uint32_t        total_exits;
    uint32_t        preempt_reload;
    uint32_t        init_exits;
    uint32_t        sipi_exits;
    uint32_t        cr_exits;
    uint32_t        nmi_exits;
    uint32_t        misconfig_streak;
    uint64_t        last_misconfig_gpa;
    uint32_t        ept_vio_streak;
    uint64_t        last_ept_vio_gpa;
    uint64_t        local_ept_gen;
    uint64_t        proc_ctls_msr;

    HV_NESTED_STATE nested;
    DEVIRT_STATE    devirt;
} HV_VCPU;

_Static_assert(offsetof(HV_VCPU, host_nmi_pending) == 0, "HV_VCPU.host_nmi_pending offset");
_Static_assert(offsetof(HV_VCPU, self) == 8, "HV_VCPU.self offset");

struct _HV_GLOBAL {
    /* Pre-allocated arena (EfiReservedMemoryType for driver, BootServicesData for test) */
    uint8_t       *arena_va;
    uint64_t       arena_pa;
    uint64_t       arena_bytes;

    /* Bump page pool inside arena */
    uint8_t       *pool_va;
    uint64_t       pool_pa;
    uint32_t       pool_total_pages;
    uint32_t       pool_used_pages;

    /* Shared paging & control structures */
    uint64_t      *host_pml4_va;
    uint64_t       host_cr3_pa;
    uint64_t      *ept_pml4_va;
    uint64_t       ept_pml4_pa;
    uint64_t       eptp;
    uint8_t       *msr_bitmap_va;
    uint64_t       msr_bitmap_pa;
    HV_MTRR_STATE  mtrr;

    /* Hardware info snapshot */
    uint32_t       cpu_count;
    uint32_t       p_core_count;
    uint32_t       e_core_count;
    uint32_t       vmx_mismatch;
    uint64_t       bsp_feature_control;
    uint64_t       bsp_vmx_basic;
    uint64_t       bsp_vmx_misc;
    uint64_t       bsp_vmx_proc2;
    uint64_t       bsp_vmx_ept_vpid;

    /* TXHC DbC state (polled ONLY from Ring -1 PREEMPTION_TIMER on CPU 0) */
    uint8_t        txhc_present;
    uint8_t        dbc_active;
    uint8_t        txhc_hidden_in_ept;
    uint8_t        target_os;
    uint64_t       txhc_bar0;
    uint32_t       txhc_dbc_offset;
    uint32_t       pch_dbc_offset;
    uint8_t       *dbc_dma_va;
    uint64_t       dbc_dma_pa;
    XHCI_DBC_STATE dbc;

    /* TCO / ACPI reset metadata */
    uint8_t        tco_found;
    uint8_t        tco_locked;
    uint8_t        acpi_reset_ok;
    uint8_t        acpi_reset_val;
    uint32_t       tco_base;
    uint32_t       tco1_cnt;
    ACPI_GAS       acpi_reset_reg;

    /* Ring -1 Dead-Man's Switch Watchdog (fed by macOS ochv-agentd via VMCALL) */
    uint8_t        wdt_armed;
    uint8_t        wdt_reset_mode;   /* OCHV_CMD_REBOOT_ACPI / WARM / COLD */
    uint8_t        boot_wdt_enabled;
    uint8_t        wdt_pad;
    uint32_t       boot_wdt_sec;
    uint32_t       wdt_timeout_ms;
    int32_t        wdt_remaining_ms;
    uint32_t       wdt_tick_ms;
    uint32_t       wdt_pet_count;
    uint64_t       tsc_khz;
    volatile uint64_t wdt_deadline_tsc;
    uint8_t        dbc_requested;

    /* Fault / control flags */
    uint8_t        nested_enabled;
    uint8_t        initialized;
    uint8_t        active;
    uint8_t        fault_latched;
    uint8_t        preempt_bsp_only;
    uint8_t        keep_ap_awake_pre_sipi;
    uint8_t        boot_diag_bar;
    volatile uint32_t ept_lock;
    volatile uint64_t ept_gen;
    volatile uint32_t wdt_lock;
    uint32_t       fault_cpu;
    uint32_t       fault_reason;
    uint32_t       fault_err;
    uint64_t       fault_rip;
    uint64_t       fault_gpa;

    /* GOP framebuffer snapshot for Ring -1 fault hex banner */
    uint64_t       fb_pa;
    uint32_t       fb_width;
    uint32_t       fb_height;
    uint32_t       fb_stride;

    /* BSP VMX MSRs snapshot for Nested VT-x / INFO */
    uint64_t       bsp_vmx_msrs[VMX_MSR_COUNT];

    /* Per-CPU state */
    HV_VCPU        vcpus[HV_MAX_CPUS];
};

/* Bump page allocator (paging_ept.c) */
void    *hv_alloc_pages(HV_GLOBAL *hv, uint32_t count, uint64_t *pa_out);
uint64_t hv_query_phys_addr_mask(void);
void     hv_read_mtrrs(HV_MTRR_STATE *mtrr);
uint8_t  hv_mtrr_type_for_range(const HV_MTRR_STATE *mtrr, uint64_t base, uint64_t size);
bool     hv_mtrr_range_needs_split(const HV_MTRR_STATE *mtrr, uint64_t base, uint64_t size);
int      hv_build_host_cr3(HV_GLOBAL *hv);
int      hv_build_ept01(HV_GLOBAL *hv);
void     hv_sync_ept01_mtrrs(HV_GLOBAL *hv);
int      hv_ept_repair_entry(HV_GLOBAL *hv, uint64_t gpa, bool force_uc);
int      hv_ept_set_range(HV_GLOBAL *hv, uint64_t pa, uint64_t size, uint64_t rwx_mask);

/* Hypervisor core (vmx.c) */
int      hv_init_global(HV_GLOBAL *hv, void *pool_va, uint64_t pool_pa, uint32_t pool_pages,
                        void *arena_va, uint64_t arena_pa, uint64_t arena_bytes);
int      hv_prepare_vmcs(HV_VCPU *vcpu, uint64_t guest_rsp, uint64_t guest_rip);
int      hv_subvert_cpu(HV_GLOBAL *hv, uint32_t cpu_id);
int      hv_vmexit_handler(HV_VCPU *vcpu, GUEST_REGS *regs);
int      hv_start_ring_minus1_dbc(HV_GLOBAL *hv);
void     hv_stop_ring_minus1_dbc(HV_GLOBAL *hv);
void     hv_capture_bsp_vmx_info(HV_GLOBAL *hv);

/* Assembly entry points (vmx_asm.S) */
int      asm_vmx_launch_cpu(HV_VCPU *vcpu);
void     asm_vmcall(uint64_t magic, uint64_t cmd, uint64_t arg1, uint64_t arg2, uint64_t out4[4]);

/* Ring -1 Watchdog tick (called from BSP Preemption Timer) */
void     hv_wdt_tick(HV_GLOBAL *hv);
void     hv_do_reset(const HV_GLOBAL *hv, uint8_t cmd);

/* Nested VT-x (src/hv/nested.c) */
int      nested_init_vcpu(HV_GLOBAL *hv, HV_VCPU *vcpu);
int      nested_handle_vmx_exit(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t exit_reason);
int      nested_handle_l2_exit(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t exit_reason);
void     hv_nested_vmlaunch_fail(HV_VCPU *vcpu, GUEST_REGS *regs);
int      hv_vmresume_fail_check(HV_VCPU *vcpu, GUEST_REGS *regs);
void     hv_vmresume_fail(HV_VCPU *vcpu);
void     hv_host_exception_fault(HV_VCPU *vcpu);
void     hv_draw_fault_banner(const HV_GLOBAL *hv, uint32_t tag, uint32_t cpu,
                              uint32_t reason, uint32_t err, uint64_t rip, uint64_t gpa);
void     hv_draw_boot_status_bar(const HV_GLOBAL *hv);
bool     nested_read_vmx_msr(HV_VCPU *vcpu, uint32_t msr, uint64_t *val_out);
bool     nested_write_feature_control(HV_VCPU *vcpu, uint64_t val);

#endif /* OCHV_HV_H */
