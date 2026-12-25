/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_ARCH_X86_H
#define OCHV_ARCH_X86_H

#include <stdint.h>
#include <stdbool.h>
#include "uefi.h"

/* Intel MSR addresses */
#define MSR_IA32_FEATURE_CONTROL        0x0000003AU
#define MSR_IA32_VMX_BASIC              0x00000480U
#define MSR_IA32_VMX_PINBASED_CTLS      0x00000481U
#define MSR_IA32_VMX_PROCBASED_CTLS     0x00000482U
#define MSR_IA32_VMX_EXIT_CTLS          0x00000483U
#define MSR_IA32_VMX_ENTRY_CTLS         0x00000484U
#define MSR_IA32_VMX_MISC               0x00000485U
#define MSR_IA32_VMX_CR0_FIXED0         0x00000486U
#define MSR_IA32_VMX_CR0_FIXED1         0x00000487U
#define MSR_IA32_VMX_CR4_FIXED0         0x00000488U
#define MSR_IA32_VMX_CR4_FIXED1         0x00000489U
#define MSR_IA32_VMX_VMCS_ENUM          0x0000048AU
#define MSR_IA32_VMX_PROCBASED_CTLS2    0x0000048BU
#define MSR_IA32_VMX_EPT_VPID_CAP       0x0000048CU
#define MSR_IA32_VMX_TRUE_PINBASED_CTLS 0x0000048DU
#define MSR_IA32_VMX_TRUE_PROCBASED_CTLS 0x0000048EU
#define MSR_IA32_VMX_TRUE_EXIT_CTLS     0x0000048FU
#define MSR_IA32_VMX_TRUE_ENTRY_CTLS    0x00000490U
#define MSR_IA32_VMX_VMFUNC             0x00000491U
#define MSR_IA32_VMX_PROCBASED_CTLS3    0x00000492U

#define MSR_IA32_SYSENTER_CS            0x00000174U
#define MSR_IA32_SYSENTER_ESP           0x00000175U
#define MSR_IA32_SYSENTER_EIP           0x00000176U
#define MSR_IA32_DEBUGCTL               0x000001D9U
#define MSR_IA32_PAT                    0x00000277U
#define MSR_IA32_EFER                   0xC0000080U
#define MSR_IA32_STAR                   0xC0000081U
#define MSR_IA32_LSTAR                  0xC0000082U
#define MSR_IA32_CSTAR                  0xC0000083U
#define MSR_IA32_FMASK                  0xC0000084U
#define MSR_IA32_FS_BASE                0xC0000100U
#define MSR_IA32_GS_BASE                0xC0000101U
#define MSR_IA32_KERNEL_GS_BASE         0xC0000102U

/* MTRR MSRs */
#define MSR_IA32_MTRRCAP                0x000000FEU
#define MSR_IA32_MTRR_PHYSBASE0         0x00000200U
#define MSR_IA32_MTRR_PHYSMASK0         0x00000201U
#define MSR_IA32_MTRR_FIX64K_00000      0x00000250U
#define MSR_IA32_MTRR_FIX16K_80000      0x00000258U
#define MSR_IA32_MTRR_FIX16K_A0000      0x00000259U
#define MSR_IA32_MTRR_FIX4K_C0000       0x00000268U
#define MSR_IA32_MTRR_DEF_TYPE          0x000002FFU

/* Control register bits */
#define CR0_PE                          (1ULL << 0)
#define CR0_TS                          (1ULL << 3)
#define CR0_NE                          (1ULL << 5)
#define CR0_NW                          (1ULL << 29)
#define CR0_CD                          (1ULL << 30)
#define CR0_PG                          (1ULL << 31)
#define CR4_PAE                         (1ULL << 5)
#define CR4_LA57                        (1ULL << 12)
#define CR4_VMXE                        (1ULL << 13)
#define CR4_PCIDE                       (1ULL << 17)
#define CR4_OSXSAVE                     (1ULL << 18)

#define VMX_MSR_COUNT                   19U

/* CPUID.1AH core types (Intel Hybrid) */
#define CPU_CORE_TYPE_UNKNOWN           0x00U
#define CPU_CORE_TYPE_ATOM              0x20U  /* E-core */
#define CPU_CORE_TYPE_CORE              0x40U  /* P-core */

/* Key IA32_FEATURE_CONTROL bits */
#define FEAT_CTRL_LOCK                  (1ULL << 0)
#define FEAT_CTRL_VMX_INSIDE_SMX        (1ULL << 1)
#define FEAT_CTRL_VMX_OUTSIDE_SMX       (1ULL << 2)

/* Key IA32_VMX_BASIC bits */
#define VMX_BASIC_TRUE_CTLS             (1ULL << 55)

/* Key IA32_VMX_PROCBASED_CTLS2 bits (high dword = allowed-1) */
#define PROC2_ENABLE_EPT                (1U << 1)
#define PROC2_ENABLE_VPID               (1U << 5)
#define PROC2_UNRESTRICTED_GUEST        (1U << 7)
#define PROC2_VMCS_SHADOWING            (1U << 14)

/* Key IA32_VMX_PROCBASED_CTLS bits (high dword = allowed-1) */
#define PROC_ACTIVATE_SECONDARY         (1U << 31)

/* Key IA32_VMX_PINBASED_CTLS bits (high dword = allowed-1) */
#define PIN_VMX_PREEMPTION_TIMER        (1U << 6)

/* Key IA32_VMX_MISC bits */
#define VMX_MISC_WAIT_FOR_SIPI          (1ULL << 8)
#define VMX_MISC_VMWRITE_ALL            (1ULL << 29)

/* Key IA32_VMX_EPT_VPID_CAP bits */
#define EPT_CAP_PAGE_1GB                (1ULL << 17)
#define EPT_CAP_INVEPT                  (1ULL << 20)
#define EPT_CAP_AD_BITS                 (1ULL << 21)
#define EPT_CAP_INVVPID                 (1ULL << 32)

#define MAX_PROBED_CPUS                 64U

typedef struct {
    uint32_t valid;
    uint32_t proc_index;
    uint32_t apic_id;
    uint32_t core_type;         /* CPUID.1AH EAX[31:24] */
    uint32_t vmx_supported;     /* CPUID.1H ECX[5] */
    uint32_t has_proc3;         /* Derived from CTLS2 bit 17 / MSR valid check */
    uint64_t feature_control;
    uint64_t vmx_msrs[VMX_MSR_COUNT]; /* 0x480 .. 0x492 */
} CPU_VMX_INFO;

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static inline void cpuid_ex(uint32_t leaf, uint32_t subleaf,
                            uint32_t *eax, uint32_t *ebx,
                            uint32_t *ecx, uint32_t *edx) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(subleaf));
    if (eax) *eax = a;
    if (ebx) *ebx = b;
    if (ecx) *ecx = c;
    if (edx) *edx = d;
}

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint16_t inw(uint16_t port) {
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline void mfence(void) {
    __asm__ volatile("mfence" : : : "memory");
}

static inline void cpu_pause(void) {
    __asm__ volatile("pause" : : : "memory");
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t read_cr0(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint64_t v) {
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint64_t read_cr3(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(uint64_t v) {
    __asm__ volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

static inline uint64_t read_cr4(void) {
    uint64_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr4(uint64_t v) {
    __asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

static inline uint64_t read_dr7(void) {
    uint64_t v;
    __asm__ volatile("mov %%dr7, %0" : "=r"(v));
    return v;
}

static inline uint64_t read_rflags(void) {
    uint64_t v;
    __asm__ volatile("pushfq; popq %0" : "=r"(v));
    return v;
}

static inline void wbinvd(void) {
    __asm__ volatile("wbinvd" : : : "memory");
}

static inline void invlpg(uint64_t addr) {
    __asm__ volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static inline void xsetbv(uint32_t idx, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("xsetbv" : : "c"(idx), "a"(lo), "d"(hi));
}

#pragma pack(push, 1)
typedef struct {
    uint16_t limit;
    uint64_t base;
} DESC_PTR;
#pragma pack(pop)

static inline void read_gdtr(DESC_PTR *gdtr) {
    __asm__ volatile("sgdt %0" : "=m"(*gdtr));
}

static inline void write_gdtr(const DESC_PTR *gdtr) {
    __asm__ volatile("lgdt %0" : : "m"(*gdtr) : "memory");
}

static inline void read_idtr(DESC_PTR *idtr) {
    __asm__ volatile("sidt %0" : "=m"(*idtr));
}

static inline void write_idtr(const DESC_PTR *idtr) {
    __asm__ volatile("lidt %0" : : "m"(*idtr) : "memory");
}

static inline uint16_t read_cs(void) { uint16_t s; __asm__ volatile("mov %%cs, %0" : "=r"(s)); return s; }
static inline uint16_t read_ds(void) { uint16_t s; __asm__ volatile("mov %%ds, %0" : "=r"(s)); return s; }
static inline uint16_t read_es(void) { uint16_t s; __asm__ volatile("mov %%es, %0" : "=r"(s)); return s; }
static inline uint16_t read_ss(void) { uint16_t s; __asm__ volatile("mov %%ss, %0" : "=r"(s)); return s; }
static inline uint16_t read_fs(void) { uint16_t s; __asm__ volatile("mov %%fs, %0" : "=r"(s)); return s; }
static inline uint16_t read_gs(void) { uint16_t s; __asm__ volatile("mov %%gs, %0" : "=r"(s)); return s; }
static inline uint16_t read_tr(void) { uint16_t s; __asm__ volatile("str %0" : "=r"(s)); return s; }
static inline uint16_t read_ldtr(void) { uint16_t s; __asm__ volatile("sldt %0" : "=r"(s)); return s; }

static inline uint32_t load_segment_limit(uint16_t sel) {
    uint32_t lim = 0;
    __asm__ volatile("lsl %1, %0" : "=r"(lim) : "r"((uint32_t)sel) : "cc");
    return lim;
}

static inline uint32_t load_segment_ar(uint16_t sel) {
    uint32_t ar = 0;
    __asm__ volatile("lar %1, %0" : "=r"(ar) : "r"((uint32_t)sel) : "cc");
    return ar;
}

static inline void hw_reset_cf9(bool cold) {
    uint8_t val = cold ? 0x0EU : 0x06U;
    outb(0x0CF9U, 0x02U);
    cpu_pause();
    outb(0x0CF9U, val);
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

static inline void hw_reset_acpi(const ACPI_GAS *reg, uint8_t val) {
    if (!reg) {
        hw_reset_cf9(false);
    }
    if (reg->AddressSpaceId == ACPI_GAS_SYSTEM_IO && reg->Address != 0) {
        outb((uint16_t)reg->Address, val);
    } else if (reg->AddressSpaceId == ACPI_GAS_SYSTEM_MEMORY && reg->Address != 0) {
        volatile uint8_t *mmio = (volatile uint8_t *)(uintptr_t)reg->Address;
        *mmio = val;
        mfence();
    } else {
        hw_reset_cf9(false);
    }
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

#endif /* OCHV_ARCH_X86_H */
