/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_VMX_H
#define OCHV_VMX_H

#include <stdint.h>
#include <stddef.h>

/* 16-bit Control Fields */
#define VMCS_VPID                           0x0000U

/* 16-bit Guest-State Fields */
#define VMCS_GUEST_ES_SELECTOR              0x0800U
#define VMCS_GUEST_CS_SELECTOR              0x0802U
#define VMCS_GUEST_SS_SELECTOR              0x0804U
#define VMCS_GUEST_DS_SELECTOR              0x0806U
#define VMCS_GUEST_FS_SELECTOR              0x0808U
#define VMCS_GUEST_GS_SELECTOR              0x080AU
#define VMCS_GUEST_LDTR_SELECTOR            0x080CU
#define VMCS_GUEST_TR_SELECTOR              0x080EU
#define VMCS_GUEST_INTR_STATUS              0x0810U

/* 16-bit Host-State Fields */
#define VMCS_HOST_ES_SELECTOR               0x0C00U
#define VMCS_HOST_CS_SELECTOR               0x0C02U
#define VMCS_HOST_SS_SELECTOR               0x0C04U
#define VMCS_HOST_DS_SELECTOR               0x0C06U
#define VMCS_HOST_FS_SELECTOR               0x0C08U
#define VMCS_HOST_GS_SELECTOR               0x0C0AU
#define VMCS_HOST_TR_SELECTOR               0x0C0CU

/* 64-bit Control Fields */
#define VMCS_IO_BITMAP_A                    0x2000U
#define VMCS_IO_BITMAP_B                    0x2002U
#define VMCS_MSR_BITMAP                     0x2004U
#define VMCS_VM_EXIT_MSR_STORE_ADDR         0x2006U
#define VMCS_VM_EXIT_MSR_LOAD_ADDR          0x2008U
#define VMCS_VM_ENTRY_MSR_LOAD_ADDR         0x200AU
#define VMCS_EXECUTIVE_VMCS_PTR             0x200CU
#define VMCS_TSC_OFFSET                     0x2010U
#define VMCS_APIC_ACCESS_ADDR               0x2014U
#define VMCS_EPT_POINTER                    0x201AU

/* 64-bit Read-Only Data Fields */
#define VMCS_GUEST_PHYSICAL_ADDRESS         0x2400U

/* 64-bit Guest-State Fields */
#define VMCS_VMCS_LINK_POINTER              0x2800U
#define VMCS_GUEST_IA32_DEBUGCTL            0x2802U
#define VMCS_GUEST_IA32_PAT                 0x2804U
#define VMCS_GUEST_IA32_EFER                0x2806U
#define VMCS_GUEST_IA32_PERF_GLOBAL_CTRL    0x2808U

/* 64-bit Host-State Fields */
#define VMCS_HOST_IA32_PAT                  0x2C00U
#define VMCS_HOST_IA32_EFER                 0x2C02U
#define VMCS_HOST_IA32_PERF_GLOBAL_CTRL     0x2C04U

/* 32-bit Control Fields */
#define VMCS_PIN_BASED_VM_EXEC_CONTROL      0x4000U
#define VMCS_CPU_BASED_VM_EXEC_CONTROL      0x4002U
#define VMCS_EXCEPTION_BITMAP               0x4004U
#define VMCS_PAGE_FAULT_ERROR_CODE_MASK     0x4006U
#define VMCS_PAGE_FAULT_ERROR_CODE_MATCH    0x4008U
#define VMCS_CR3_TARGET_COUNT               0x400AU
#define VMCS_VM_EXIT_CONTROLS               0x400CU
#define VMCS_VM_EXIT_MSR_STORE_COUNT        0x400EU
#define VMCS_VM_EXIT_MSR_LOAD_COUNT         0x4010U
#define VMCS_VM_ENTRY_CONTROLS              0x4012U
#define VMCS_VM_ENTRY_MSR_LOAD_COUNT        0x4014U
#define VMCS_VM_ENTRY_INTR_INFO_FIELD       0x4016U
#define VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE  0x4018U
#define VMCS_VM_ENTRY_INSTRUCTION_LEN       0x401AU
#define VMCS_TPR_THRESHOLD                  0x401CU
#define VMCS_SECONDARY_VM_EXEC_CONTROL      0x401EU

/* 32-bit Read-Only Data Fields */
#define VMCS_VM_INSTRUCTION_ERROR           0x4400U
#define VMCS_VM_EXIT_REASON                 0x4402U
#define VMCS_VM_EXIT_INTR_INFO              0x4404U
#define VMCS_VM_EXIT_INTR_ERR_CODE          0x4406U
#define VMCS_IDT_VECTORING_INFO             0x4408U
#define VMCS_IDT_VECTORING_ERR_CODE         0x440AU
#define VMCS_VM_EXIT_INSTRUCTION_LEN        0x440CU
#define VMCS_VM_EXIT_INSTRUCTION_INFO       0x440EU

/* 32-bit Guest-State Fields */
#define VMCS_GUEST_ES_LIMIT                 0x4800U
#define VMCS_GUEST_CS_LIMIT                 0x4802U
#define VMCS_GUEST_SS_LIMIT                 0x4804U
#define VMCS_GUEST_DS_LIMIT                 0x4806U
#define VMCS_GUEST_FS_LIMIT                 0x4808U
#define VMCS_GUEST_GS_LIMIT                 0x480AU
#define VMCS_GUEST_LDTR_LIMIT               0x480CU
#define VMCS_GUEST_TR_LIMIT                 0x480EU
#define VMCS_GUEST_GDTR_LIMIT               0x4810U
#define VMCS_GUEST_IDTR_LIMIT               0x4812U
#define VMCS_GUEST_ES_AR_BYTES              0x4814U
#define VMCS_GUEST_CS_AR_BYTES              0x4816U
#define VMCS_GUEST_SS_AR_BYTES              0x4818U
#define VMCS_GUEST_DS_AR_BYTES              0x481AU
#define VMCS_GUEST_FS_AR_BYTES              0x481CU
#define VMCS_GUEST_GS_AR_BYTES              0x481EU
#define VMCS_GUEST_LDTR_AR_BYTES            0x4820U
#define VMCS_GUEST_TR_AR_BYTES              0x4822U
#define VMCS_GUEST_INTERRUPTIBILITY_INFO    0x4824U
#define VMCS_GUEST_ACTIVITY_STATE           0x4826U
#define VMCS_GUEST_SMBASE                   0x4828U
#define VMCS_GUEST_SYSENTER_CS              0x482AU
#define VMCS_GUEST_PREEMPTION_TIMER_VALUE   0x482EU

/* 32-bit Host-State Fields */
#define VMCS_HOST_IA32_SYSENTER_CS          0x4C00U

/* Natural-Width Control Fields */
#define VMCS_CR0_GUEST_HOST_MASK            0x6000U
#define VMCS_CR4_GUEST_HOST_MASK            0x6002U
#define VMCS_CR0_READ_SHADOW                0x6004U
#define VMCS_CR4_READ_SHADOW                0x6006U
#define VMCS_CR3_TARGET_VALUE0              0x6008U
#define VMCS_CR3_TARGET_VALUE1              0x600AU
#define VMCS_CR3_TARGET_VALUE2              0x600CU
#define VMCS_CR3_TARGET_VALUE3              0x600EU

/* Natural-Width Read-Only Data Fields */
#define VMCS_EXIT_QUALIFICATION             0x6400U
#define VMCS_GUEST_LINEAR_ADDRESS           0x640AU

/* Natural-Width Guest-State Fields */
#define VMCS_GUEST_CR0                      0x6800U
#define VMCS_GUEST_CR3                      0x6802U
#define VMCS_GUEST_CR4                      0x6804U
#define VMCS_GUEST_ES_BASE                  0x6806U
#define VMCS_GUEST_CS_BASE                  0x6808U
#define VMCS_GUEST_SS_BASE                  0x680AU
#define VMCS_GUEST_DS_BASE                  0x680CU
#define VMCS_GUEST_FS_BASE                  0x680EU
#define VMCS_GUEST_GS_BASE                  0x6810U
#define VMCS_GUEST_LDTR_BASE                0x6812U
#define VMCS_GUEST_TR_BASE                  0x6814U
#define VMCS_GUEST_GDTR_BASE                0x6816U
#define VMCS_GUEST_IDTR_BASE                0x6818U
#define VMCS_GUEST_DR7                      0x681AU
#define VMCS_GUEST_RSP                      0x681CU
#define VMCS_GUEST_RIP                      0x681EU
#define VMCS_GUEST_RFLAGS                   0x6820U
#define VMCS_GUEST_PENDING_DBG_EXCEPTIONS   0x6822U
#define VMCS_GUEST_SYSENTER_ESP             0x6824U
#define VMCS_GUEST_SYSENTER_EIP             0x6826U

/* Natural-Width Host-State Fields */
#define VMCS_HOST_CR0                       0x6C00U
#define VMCS_HOST_CR3                       0x6C02U
#define VMCS_HOST_CR4                       0x6C04U
#define VMCS_HOST_FS_BASE                   0x6C06U
#define VMCS_HOST_GS_BASE                   0x6C08U
#define VMCS_HOST_TR_BASE                   0x6C0AU
#define VMCS_HOST_GDTR_BASE                 0x6C0CU
#define VMCS_HOST_IDTR_BASE                 0x6C0EU
#define VMCS_HOST_IA32_SYSENTER_ESP         0x6C10U
#define VMCS_HOST_IA32_SYSENTER_EIP         0x6C12U
#define VMCS_HOST_RSP                       0x6C14U
#define VMCS_HOST_RIP                       0x6C16U

/* Control bits */
#define PIN_BASED_EXTINT_EXITING            (1U << 0)
#define PIN_BASED_NMI_EXITING               (1U << 3)
#define PIN_BASED_VIRTUAL_NMIS              (1U << 5)
#define PIN_BASED_PREEMPTION_TIMER          (1U << 6)

#define CPU_BASED_HLT_EXITING               (1U << 7)
#define CPU_BASED_MWAIT_EXITING             (1U << 10)
#define CPU_BASED_NMI_WINDOW_EXITING        (1U << 22)
#define CPU_BASED_USE_MSR_BITMAPS           (1U << 28)
#define CPU_BASED_ACTIVATE_SECONDARY        (1U << 31)

#define SECONDARY_ENABLE_EPT                (1U << 1)
#define SECONDARY_ENABLE_RDTSCP             (1U << 3)
#define SECONDARY_ENABLE_VPID               (1U << 5)
#define SECONDARY_UNRESTRICTED_GUEST        (1U << 7)
#define SECONDARY_ENABLE_INVPCID            (1U << 12)
#define SECONDARY_ENABLE_XSAVES             (1U << 20)
#define SECONDARY_ENABLE_USER_WAIT_PAUSE    (1U << 26)

#define VM_EXIT_SAVE_DEBUG_CTLS             (1U << 2)
#define VM_EXIT_HOST_ADDR_SPACE_SIZE        (1U << 9)
#define VM_EXIT_ACK_INTR_ON_EXIT            (1U << 15)
#define VM_EXIT_SAVE_IA32_PAT               (1U << 18)
#define VM_EXIT_LOAD_IA32_PAT               (1U << 19)
#define VM_EXIT_SAVE_IA32_EFER              (1U << 20)
#define VM_EXIT_LOAD_IA32_EFER              (1U << 21)
#define VM_EXIT_SAVE_PREEMPTION_TIMER       (1U << 22)

#define VM_ENTRY_LOAD_DEBUG_CTLS            (1U << 2)
#define VM_ENTRY_IA32E_MODE                 (1U << 9)
#define VM_ENTRY_LOAD_IA32_PAT              (1U << 14)
#define VM_ENTRY_LOAD_IA32_EFER             (1U << 15)

/* Guest activity states */
#define GUEST_ACTIVITY_ACTIVE               0U
#define GUEST_ACTIVITY_HLT                  1U
#define GUEST_ACTIVITY_SHUTDOWN             2U
#define GUEST_ACTIVITY_WAIT_FOR_SIPI        3U

/* VM-Exit reasons */
#define EXIT_REASON_EXCEPTION_NMI           0U
#define EXIT_REASON_EXT_INT                 1U
#define EXIT_REASON_TRIPLE_FAULT            2U
#define EXIT_REASON_INIT_SIGNAL             3U
#define EXIT_REASON_SIPI_SIGNAL             4U
#define EXIT_REASON_NMI_WINDOW              8U
#define EXIT_REASON_CPUID                   10U
#define EXIT_REASON_HLT                     12U
#define EXIT_REASON_INVD                    13U
#define EXIT_REASON_VMCALL                  18U
#define EXIT_REASON_VMCLEAR                 19U
#define EXIT_REASON_VMLAUNCH                20U
#define EXIT_REASON_VMPTRLD                 21U
#define EXIT_REASON_VMPTRST                 22U
#define EXIT_REASON_VMREAD                  23U
#define EXIT_REASON_VMRESUME                24U
#define EXIT_REASON_VMWRITE                 25U
#define EXIT_REASON_VMXOFF                  26U
#define EXIT_REASON_VMXON                   27U
#define EXIT_REASON_CR_ACCESS               28U
#define EXIT_REASON_IO_INSN                 30U
#define EXIT_REASON_MSR_READ                31U
#define EXIT_REASON_MSR_WRITE               32U
#define EXIT_REASON_MWAIT                   36U
#define EXIT_REASON_EPT_VIOLATION           48U
#define EXIT_REASON_EPT_MISCONFIG           49U
#define EXIT_REASON_INVEPT                  50U
#define EXIT_REASON_PREEMPTION_TIMER        52U
#define EXIT_REASON_INVVPID                 53U
#define EXIT_REASON_XSETBV                  55U
#define EXIT_REASON_VMFUNC                  59U

/* EPT entry flags & memory types */
#define EPT_READ                            (1ULL << 0)
#define EPT_WRITE                           (1ULL << 1)
#define EPT_EXEC                            (1ULL << 2)
#define EPT_RWX                             (EPT_READ | EPT_WRITE | EPT_EXEC)
#define EPT_LARGE_PAGE                      (1ULL << 7)
#define EPT_MEMTYPE_UC                      (0ULL << 3)
#define EPT_MEMTYPE_WC                      (1ULL << 3)
#define EPT_MEMTYPE_WT                      (4ULL << 3)
#define EPT_MEMTYPE_WP                      (5ULL << 3)
#define EPT_MEMTYPE_WB                      (6ULL << 3)

#define EPT_MT_UC                           0U
#define EPT_MT_WC                           1U
#define EPT_MT_WT                           4U
#define EPT_MT_WP                           5U
#define EPT_MT_WB                           6U

#define INVEPT_TYPE_SINGLE_CONTEXT          1ULL
#define INVEPT_TYPE_ALL_CONTEXTS            2ULL
#define INVVPID_TYPE_SINGLE_CONTEXT         1ULL
#define INVVPID_TYPE_ALL_CONTEXTS           2ULL

/* VM-Entry interruption info for injecting #GP / #UD */
#define INTR_INFO_VECTOR_UD                 6U
#define INTR_INFO_VECTOR_GP                 13U
#define INTR_INFO_TYPE_NMI                  (2U << 8)
#define INTR_INFO_TYPE_HW_EXCEP             (3U << 8)
#define INTR_INFO_DELIVER_ERRCODE           (1U << 11)
#define INTR_INFO_VALID                     (1U << 31)

/* Return codes from hv_vmexit_handler */
#define VMEXIT_RESUME                       0
#define VMEXIT_DEVIRT                       1
#define VMEXIT_LAUNCH_L2                    2

#pragma pack(push, 1)
typedef struct {
    uint64_t eptp;
    uint64_t reserved;
} INVEPT_DESC;

typedef struct {
    uint64_t vpid;
    uint64_t linear_addr;
} INVVPID_DESC;

/* Matches exact push order in src/hv/vmx_asm.S (low address = rax). */
typedef struct {
    uint64_t rax;
    uint64_t rcx;
    uint64_t rdx;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t r8;
    uint64_t r9;
    uint64_t r10;
    uint64_t r11;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
} GUEST_REGS;

/* Devirt return block filled by C and consumed by vmx_asm.S */
typedef struct {
    uint64_t rip;        /* 0x00 */
    uint64_t rsp;        /* 0x08 */
    uint64_t rflags;     /* 0x10 */
    uint64_t cr3;        /* 0x18 */
    uint64_t cr4;        /* 0x20 */
    uint64_t fs_base;    /* 0x28 */
    uint64_t gs_base;    /* 0x30 */
    uint16_t gdtr_limit; /* 0x38 (exact DESC_PTR for lgdt) */
    uint64_t gdtr_base;  /* 0x3A */
    uint16_t idtr_limit; /* 0x42 (exact DESC_PTR for lidt) */
    uint64_t idtr_base;  /* 0x44 */
    uint16_t cs_sel;     /* 0x4C */
    uint16_t ss_sel;     /* 0x4E */
    uint16_t ds_sel;     /* 0x50 */
    uint16_t es_sel;     /* 0x52 */
    uint16_t fs_sel;     /* 0x54 */
    uint16_t gs_sel;     /* 0x56 */
} DEVIRT_STATE;
#pragma pack(pop)

_Static_assert(sizeof(GUEST_REGS) == 15 * 8, "GUEST_REGS size");
_Static_assert(sizeof(DEVIRT_STATE) == 88, "DEVIRT_STATE size");
_Static_assert(offsetof(DEVIRT_STATE, gdtr_limit) == 0x38, "DEVIRT_STATE gdtr_limit");
_Static_assert(offsetof(DEVIRT_STATE, idtr_limit) == 0x42, "DEVIRT_STATE idtr_limit");
_Static_assert(offsetof(DEVIRT_STATE, cs_sel) == 0x4C, "DEVIRT_STATE cs_sel");
_Static_assert(offsetof(DEVIRT_STATE, ds_sel) == 0x50, "DEVIRT_STATE ds_sel");

/* Assembly helpers (src/hv/vmx_asm.S) */
int asm_vmxon(uint64_t *pa);
int asm_vmxoff(void);
int asm_vmclear(uint64_t *pa);
int asm_vmptrld(uint64_t *pa);
int asm_vmread(uint64_t field, uint64_t *out);
int asm_vmwrite(uint64_t field, uint64_t val);
int asm_invept(uint64_t type, INVEPT_DESC *desc);
int asm_invvpid(uint64_t type, INVVPID_DESC *desc);
void asm_vmx_vmexit_entry(void);
void asm_host_exc_stub(void);
void asm_host_nmi_stub(void);

static inline uint64_t vmcs_read(uint64_t field) {
    uint64_t val = 0;
    asm_vmread(field, &val);
    return val;
}

static inline int vmcs_write(uint64_t field, uint64_t val) {
    return asm_vmwrite(field, val);
}

#endif /* OCHV_VMX_H */
