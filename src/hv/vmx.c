/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch_x86.h"
#include "vmx.h"
#include "hv.h"
#include "protocol.h"

extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);

static uint32_t adjust_vmx_ctl(uint32_t desired, uint64_t msr_val) {
    uint32_t allowed0 = (uint32_t)(msr_val & 0xFFFFFFFFU);
    uint32_t allowed1 = (uint32_t)(msr_val >> 32);
    return (desired | allowed0) & allowed1;
}

static uint64_t adjust_cr(uint64_t cr, uint64_t fixed0, uint64_t fixed1) {
    return (cr | fixed0) & fixed1;
}

static void invvpid_vcpu(const HV_VCPU *vcpu) {
    INVVPID_DESC vd = { (uint64_t)(vcpu->cpu_id + 1U), 0 };
    asm_invvpid(INVVPID_TYPE_SINGLE_CONTEXT, &vd);
}

static void fb_put_pixel(volatile uint32_t *fb, uint32_t stride, uint32_t max_h,
                         uint32_t x, uint32_t y, uint32_t color) {
    if (x < stride && y < max_h) {
        fb[(uint64_t)y * (uint64_t)stride + (uint64_t)x] = color;
    }
}

static void fb_draw_hex_nibble(volatile uint32_t *fb, uint32_t stride, uint32_t max_h,
                               uint32_t x0, uint32_t y0, uint8_t nib, uint32_t fg) {
    static const uint8_t font[16][5] = {
        { 0xF, 0x9, 0x9, 0x9, 0xF },
        { 0x2, 0x6, 0x2, 0x2, 0x7 },
        { 0xF, 0x1, 0xF, 0x8, 0xF },
        { 0xF, 0x1, 0xF, 0x1, 0xF },
        { 0x9, 0x9, 0xF, 0x1, 0x1 },
        { 0xF, 0x8, 0xF, 0x1, 0xF },
        { 0xF, 0x8, 0xF, 0x9, 0xF },
        { 0xF, 0x1, 0x2, 0x4, 0x4 },
        { 0xF, 0x9, 0xF, 0x9, 0xF },
        { 0xF, 0x9, 0xF, 0x1, 0xF },
        { 0x6, 0x9, 0xF, 0x9, 0x9 },
        { 0xE, 0x9, 0xE, 0x9, 0xE },
        { 0xF, 0x8, 0x8, 0x8, 0xF },
        { 0xE, 0x9, 0x9, 0x9, 0xE },
        { 0xF, 0x8, 0xE, 0x8, 0xF },
        { 0xF, 0x8, 0xE, 0x8, 0x8 },
    };
    const uint8_t *g = font[nib & 0xFU];
    for (uint32_t r = 0; r < 5U; r++) {
        uint8_t row = g[r];
        for (uint32_t c = 0; c < 4U; c++) {
            if (row & (uint8_t)(1U << (3U - c))) {
                for (uint32_t sy = 0; sy < 2U; sy++) {
                    for (uint32_t sx = 0; sx < 2U; sx++) {
                        fb_put_pixel(fb, stride, max_h,
                                     x0 + c * 2U + sx, y0 + r * 2U + sy, fg);
                    }
                }
            }
        }
    }
}

static uint32_t fb_draw_hex_val(volatile uint32_t *fb, uint32_t stride, uint32_t max_h,
                                uint32_t x, uint32_t y, uint32_t val, uint32_t digits, uint32_t fg) {
    for (uint32_t i = 0; i < digits; i++) {
        uint32_t shift = (digits - 1U - i) * 4U;
        fb_draw_hex_nibble(fb, stride, max_h, x, y, (uint8_t)((val >> shift) & 0xFU), fg);
        x += 10U;
    }
    return x + 10U;
}

void hv_draw_fault_banner(const HV_GLOBAL *hv, uint32_t tag, uint32_t cpu,
                          uint32_t reason, uint32_t err, uint64_t rip, uint64_t gpa) {
    if (!hv || !hv->boot_diag_bar || hv->fb_pa == 0 || hv->fb_pa >= (1ULL << 42) ||
        hv->fb_stride < 320U || hv->fb_height < 32U) {
        return;
    }
    uint64_t bytes = (uint64_t)hv->fb_stride * 20ULL * 4ULL;
    if (bytes > (1ULL << 42) - hv->fb_pa) {
        return;
    }
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)hv->fb_pa;
    uint32_t bar_w = (hv->fb_width > 0U && hv->fb_width <= hv->fb_stride)
                     ? hv->fb_width : hv->fb_stride;
    if (bar_w > 4096U) bar_w = 4096U;
    for (uint32_t y = 0; y < 20U; y++) {
        for (uint32_t x = 0; x < bar_w; x++) {
            fb[(uint64_t)y * (uint64_t)hv->fb_stride + (uint64_t)x] = 0x00FF0000U;
        }
    }
    uint32_t x = 6U;
    uint32_t y = 5U;
    x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, tag, 2U, 0x00FFFFFFU);
    x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, cpu, 2U, 0x00FFFFFFU);
    x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, reason, 2U, 0x00FFFFFFU);
    x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, err, 8U, 0x00FFFFFFU);
    x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, (uint32_t)rip, 8U, 0x00FFFFFFU);
    (void)fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, y, (uint32_t)gpa, 8U, 0x00FFFFFFU);
}

void hv_draw_boot_status_bar(const HV_GLOBAL *hv) {
    if (!hv || hv->fb_pa == 0 || hv->fb_pa >= (1ULL << 42) ||
        hv->fb_stride < 520U || hv->fb_height < 32U) {
        return;
    }
    uint64_t bytes = (uint64_t)hv->fb_stride * 20ULL * 4ULL;
    if (bytes > (1ULL << 42) - hv->fb_pa) {
        return;
    }
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)hv->fb_pa;
    uint32_t bar_w = (hv->fb_width > 0U && hv->fb_width <= hv->fb_stride)
                     ? hv->fb_width : hv->fb_stride;
    if (bar_w > 4096U) bar_w = 4096U;
    for (uint32_t y = 0; y < 20U; y++) {
        for (uint32_t x = 0; x < bar_w; x++) {
            fb[(uint64_t)y * (uint64_t)hv->fb_stride + (uint64_t)x] = 0x00002266U;
        }
    }
    uint32_t n = hv->cpu_count;
    if (n > 20U) n = 20U;
    uint32_t x = 6U;
    for (uint32_t i = 0; i < n; i++) {
        const HV_VCPU *v = &hv->vcpus[i];
        uint8_t st;
        if (v->triple_faulted) {
            st = 0xFU;
        } else if (!v->subverted) {
            st = 0x0U;
        } else if (v->init_exits == 0U && v->sipi_exits == 0U) {
            st = 0x1U;
        } else if (v->wait_for_sipi) {
            st = 0x2U;
        } else if (v->sipi_exits > 0U && v->cr_exits == 0U) {
            st = 0x3U;
        } else {
            st = 0x4U;
        }
        fb_draw_hex_nibble(fb, hv->fb_stride, hv->fb_height, x, 5U, st,
                           (st == 4U) ? 0x0000FF88U : 0x00FFFF00U);
        x += 10U;
        if ((i & 3U) == 3U) x += 6U;
    }
    uint32_t stuck = 0U;
    for (uint32_t i = 1U; i < n; i++) {
        const HV_VCPU *v = &hv->vcpus[i];
        if (v->sipi_exits == 0U || v->cr_exits == 0U || v->wait_for_sipi || v->triple_faulted) {
            stuck = i;
            break;
        }
    }
    if (stuck != 0U) {
        const HV_VCPU *v = &hv->vcpus[stuck];
        x += 8U;
        x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, stuck, 2U, 0x00FFFFFFU);
        x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, v->apic_id, 2U, 0x00FFFFFFU);
        x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, v->init_exits, 2U, 0x00FFFFFFU);
        x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, v->sipi_exits, 2U, 0x00FFFFFFU);
        x = fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, v->last_exit_reason, 2U, 0x00FFFFFFU);
        (void)fb_draw_hex_val(fb, hv->fb_stride, hv->fb_height, x, 5U, (uint32_t)v->last_rip, 8U, 0x00FFFFFFU);
    }
}

static uint64_t gdt_entry_base(const uint8_t *gdt, uint16_t sel) {
    uint16_t idx = sel & 0xFFF8U;
    if (idx == 0) return 0;
    const uint8_t *d = gdt + idx;
    uint64_t base = (uint64_t)d[2] | ((uint64_t)d[3] << 8) |
                    ((uint64_t)d[4] << 16) | ((uint64_t)d[7] << 24);
    uint8_t type = d[5] & 0x1FU;
    /* System descriptors (TSS/LDT) are 16 bytes in IA-32e mode. */
    if ((d[5] & 0x10U) == 0 && (type == 0x09U || type == 0x0BU || type == 0x02U)) {
        uint32_t hi = 0;
        memcpy(&hi, d + 8, 4);
        base |= ((uint64_t)hi << 32);
    }
    return base;
}

static uint32_t seg_ar_from_sel(uint16_t sel) {
    if (sel == 0) {
        return 0x10000U; /* unusable */
    }
    uint32_t ar = load_segment_ar(sel);
    return (ar >> 8) & 0xF0FFU;
}

static void setup_host_gdt_tss_idt(HV_VCPU *vcpu) {
    memset(vcpu->host_gdt, 0, sizeof(vcpu->host_gdt));
    memset(&vcpu->host_tss, 0, sizeof(vcpu->host_tss));
    memset(vcpu->host_idt, 0, sizeof(vcpu->host_idt));

    /* 0x00: Null, 0x08: Code64 (DPL0, L=1), 0x10: Data64 (DPL0, RW) */
    vcpu->host_gdt[1] = 0x00AF9A000000FFFFULL;
    vcpu->host_gdt[2] = 0x00CF92000000FFFFULL;

    /* 0x18..0x27: 16-byte 64-bit Busy TSS descriptor (type=0xB, P=1) */
    vcpu->host_tss.iopb_offset = (uint16_t)sizeof(HV_TSS64);
    uint64_t tss_base = (uint64_t)(uintptr_t)&vcpu->host_tss;
    uint32_t tss_limit = (uint32_t)(sizeof(HV_TSS64) - 1U);
    uint64_t lo = (tss_limit & 0xFFFFULL) |
                  ((tss_base & 0xFFFFFFULL) << 16) |
                  (0x8BULL << 40) |
                  (((uint64_t)(tss_limit >> 16) & 0xFULL) << 48) |
                  (((tss_base >> 24) & 0xFFULL) << 56);
    uint64_t hi = (tss_base >> 32) & 0xFFFFFFFFULL;
    vcpu->host_gdt[3] = lo;
    vcpu->host_gdt[4] = hi;

    /* Minimal Host IDT pointing exceptions 0..31 to halting stub */
    uint64_t stub = (uint64_t)(uintptr_t)asm_host_exc_stub;
    for (int i = 0; i < 32; i++) {
        vcpu->host_idt[i].offset_low = (uint16_t)(stub & 0xFFFFU);
        vcpu->host_idt[i].selector = 0x08U;
        vcpu->host_idt[i].ist = 0;
        vcpu->host_idt[i].type_attr = 0x8EU; /* Interrupt Gate, P=1, DPL=0 */
        vcpu->host_idt[i].offset_mid = (uint16_t)((stub >> 16) & 0xFFFFU);
        vcpu->host_idt[i].offset_high = (uint32_t)(stub >> 32);
        vcpu->host_idt[i].reserved = 0;
    }
    /* Vector 2 (NMI) must return via iretq instead of halting the core. */
    uint64_t nmi_stub = (uint64_t)(uintptr_t)asm_host_nmi_stub;
    vcpu->host_idt[2].offset_low = (uint16_t)(nmi_stub & 0xFFFFU);
    vcpu->host_idt[2].offset_mid = (uint16_t)((nmi_stub >> 16) & 0xFFFFU);
    vcpu->host_idt[2].offset_high = (uint32_t)(nmi_stub >> 32);
}

static void set_msr_bitmap_write(uint8_t *bm, uint32_t msr) {
    if (msr <= 0x1FFFU) {
        bm[2048U + (msr >> 3)] |= (uint8_t)(1U << (msr & 7U));
    }
}

static bool is_mtrr_msr(uint32_t msr) {
    if (msr >= MSR_IA32_MTRR_PHYSBASE0 && msr <= 0x21FU) return true;
    if (msr == MSR_IA32_MTRR_FIX64K_00000 ||
        msr == MSR_IA32_MTRR_FIX16K_80000 ||
        msr == MSR_IA32_MTRR_FIX16K_A0000 ||
        msr == MSR_IA32_MTRR_DEF_TYPE) {
        return true;
    }
    if (msr >= MSR_IA32_MTRR_FIX4K_C0000 && msr <= 0x26FU) return true;
    return false;
}

static bool is_valid_mtrr_type(uint8_t t) {
    return (t == EPT_MT_UC || t == EPT_MT_WC || t == EPT_MT_WT || t == EPT_MT_WP || t == EPT_MT_WB);
}

static bool is_valid_mtrr_write(const HV_GLOBAL *hv, uint32_t msr, uint64_t val) {
    uint64_t phys_mask = (hv && hv->mtrr.phys_mask) ? hv->mtrr.phys_mask : hv_query_phys_addr_mask();
    if (msr == MSR_IA32_MTRR_DEF_TYPE) {
        if ((val & ~0xCFFULL) != 0ULL) return false;
        return is_valid_mtrr_type((uint8_t)(val & 0xFFU));
    }
    if (msr >= MSR_IA32_MTRR_PHYSBASE0 && msr <= 0x21FU) {
        if ((msr & 1U) == 0U) {
            if ((val & 0xF00ULL) != 0ULL) return false;
            if (((val & ~0xFFFULL) & ~phys_mask) != 0ULL) return false;
            return is_valid_mtrr_type((uint8_t)(val & 0xFFU));
        }
        if ((val & 0x7FFULL) != 0ULL) return false;
        if (((val & ~0xFFFULL) & ~phys_mask) != 0ULL) return false;
        return true;
    }
    for (int i = 0; i < 8; i++) {
        if (!is_valid_mtrr_type((uint8_t)((val >> (i * 8)) & 0xFFU))) {
            return false;
        }
    }
    return true;
}

static inline void wdt_lock_acquire(HV_GLOBAL *hv) {
    while (__sync_lock_test_and_set(&hv->wdt_lock, 1U)) {
        cpu_pause();
    }
}

static inline void wdt_lock_release(HV_GLOBAL *hv) {
    __sync_lock_release(&hv->wdt_lock);
}

static void hv_maybe_sync_local_ept(HV_VCPU *vcpu) {
    HV_GLOBAL *hv = vcpu->hv;
    uint64_t gen = __atomic_load_n(&hv->ept_gen, __ATOMIC_ACQUIRE);
    if (vcpu->local_ept_gen != gen) {
        INVEPT_DESC ed = { hv->eptp, 0 };
        asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
        vcpu->local_ept_gen = gen;
    }
}

static void set_msr_bitmap_rw(uint8_t *bm, uint32_t msr) {
    uint32_t bit, byte_idx;
    uint8_t mask;
    if (msr <= 0x1FFFU) {
        bit = msr;
        byte_idx = bit >> 3;
        mask = (uint8_t)(1U << (bit & 7U));
        bm[byte_idx] |= mask;           /* read low (0x000..0x3FF) */
        bm[2048U + byte_idx] |= mask;   /* write low (0x800..0xBFF) */
    } else if (msr >= 0xC0000000U && msr <= 0xC0001FFFU) {
        bit = msr - 0xC0000000U;
        byte_idx = bit >> 3;
        mask = (uint8_t)(1U << (bit & 7U));
        bm[1024U + byte_idx] |= mask;   /* read high */
        bm[3072U + byte_idx] |= mask;   /* write high */
    }
}

void hv_capture_bsp_vmx_info(HV_GLOBAL *hv) {
    uint32_t eax, ebx, ecx, edx;
    cpuid_ex(1, 0, &eax, &ebx, &ecx, &edx);
    if (!((ecx >> 5) & 1U)) {
        return;
    }
    hv->bsp_feature_control = rdmsr(MSR_IA32_FEATURE_CONTROL);
    for (uint32_t i = 0; i < 18U; i++) {
        hv->bsp_vmx_msrs[i] = rdmsr(MSR_IA32_VMX_BASIC + i);
    }
    uint32_t proc_hi = (uint32_t)(hv->bsp_vmx_msrs[2] >> 32);
    hv->bsp_vmx_msrs[18] = (proc_hi & (1U << 17)) ? rdmsr(MSR_IA32_VMX_PROCBASED_CTLS3) : 0;
    hv->bsp_vmx_basic = hv->bsp_vmx_msrs[0];
    hv->bsp_vmx_misc = hv->bsp_vmx_msrs[5];
    hv->bsp_vmx_proc2 = hv->bsp_vmx_msrs[11];
    hv->bsp_vmx_ept_vpid = hv->bsp_vmx_msrs[12];
}

int hv_init_global(HV_GLOBAL *hv, void *pool_va, uint64_t pool_pa, uint32_t pool_pages,
                   void *arena_va, uint64_t arena_pa, uint64_t arena_bytes) {
    if (!hv || !pool_va || pool_pages < 128U) {
        return -1;
    }
    hv->arena_va = (uint8_t *)arena_va;
    hv->arena_pa = arena_pa;
    hv->arena_bytes = arena_bytes;
    hv->pool_va = (uint8_t *)pool_va;
    hv->pool_pa = pool_pa;
    hv->pool_total_pages = pool_pages;
    hv->pool_used_pages = 0;
    hv->nested_enabled = 1;
    hv->wdt_tick_ms = HV_PREEMPT_TICK_MS;
    hv->wdt_reset_mode = OCHV_CMD_REBOOT_ACPI;
    if (hv->tsc_khz == 0ULL) {
        hv->tsc_khz = 2400000ULL;
    }

    hv_capture_bsp_vmx_info(hv);

    /* Allocate 4KB MSR bitmap: intercept 0x3A, 0x480..0x492 (RW), and MTRR MSR writes. */
    hv->msr_bitmap_va = (uint8_t *)hv_alloc_pages(hv, 1, &hv->msr_bitmap_pa);
    if (!hv->msr_bitmap_va) return -1;
    set_msr_bitmap_rw(hv->msr_bitmap_va, MSR_IA32_FEATURE_CONTROL);
    for (uint32_t msr = MSR_IA32_VMX_BASIC; msr <= MSR_IA32_VMX_PROCBASED_CTLS3; msr++) {
        set_msr_bitmap_rw(hv->msr_bitmap_va, msr);
    }
    /* Intercept writes only to MTRR MSRs so runtime GPU/BAR updates sync EPT01. */
    for (uint32_t msr = MSR_IA32_MTRR_PHYSBASE0; msr <= 0x21FU; msr++) {
        set_msr_bitmap_write(hv->msr_bitmap_va, msr);
    }
    set_msr_bitmap_write(hv->msr_bitmap_va, MSR_IA32_MTRR_FIX64K_00000);
    set_msr_bitmap_write(hv->msr_bitmap_va, MSR_IA32_MTRR_FIX16K_80000);
    set_msr_bitmap_write(hv->msr_bitmap_va, MSR_IA32_MTRR_FIX16K_A0000);
    for (uint32_t msr = MSR_IA32_MTRR_FIX4K_C0000; msr <= 0x26FU; msr++) {
        set_msr_bitmap_write(hv->msr_bitmap_va, msr);
    }
    set_msr_bitmap_write(hv->msr_bitmap_va, MSR_IA32_MTRR_DEF_TYPE);

    if (hv_build_host_cr3(hv) != 0) return -2;
    if (hv_build_ept01(hv) != 0) return -3;

    /* Allocate per-CPU VMXON, VMCS01, VMCS02 (for M3), and 16KB Host stack. */
    for (uint32_t i = 0; i < HV_MAX_CPUS; i++) {
        HV_VCPU *v = &hv->vcpus[i];
        v->self = v;
        v->hv = hv;
        v->cpu_id = i;
        v->preempt_reload = HV_PREEMPT_TICKS_DEFAULT;
        v->vmxon_va = (uint8_t *)hv_alloc_pages(hv, 1, &v->vmxon_pa);
        v->vmcs01_va = (uint8_t *)hv_alloc_pages(hv, 1, &v->vmcs01_pa);
        v->vmcs02_va = (uint8_t *)hv_alloc_pages(hv, 1, &v->vmcs02_pa);
        v->host_stack_va = (uint8_t *)hv_alloc_pages(hv, HV_HOST_STACK_SIZE / 4096U, NULL);
        if (!v->vmxon_va || !v->vmcs01_va || !v->vmcs02_va || !v->host_stack_va) {
            return -4;
        }
        v->host_stack_top = (uint64_t)(uintptr_t)(v->host_stack_va + HV_HOST_STACK_SIZE);
        /* Store vcpu pointer at [stack_top - 8]; HOST_RSP = stack_top - 48 (16B aligned). */
        *(uint64_t *)(uintptr_t)(v->host_stack_top - 8ULL) = (uint64_t)(uintptr_t)v;
        if (nested_init_vcpu(hv, v) != 0) {
            return -5;
        }
    }

    hv->initialized = 1;
    return 0;
}

int hv_prepare_vmcs(HV_VCPU *vcpu, uint64_t guest_rsp, uint64_t guest_rip) {
    HV_GLOBAL *hv = vcpu->hv;
    uint32_t vmcs_rev = (uint32_t)(rdmsr(MSR_IA32_VMX_BASIC) & 0x7FFFFFFFU);

    /* Record CPU identity */
    uint32_t eax, ebx, ecx, edx;
    cpuid_ex(1, 0, &eax, &ebx, &ecx, &edx);
    bool has_xsave = ((ecx >> 26) & 1U) != 0;
    vcpu->apic_id = (ebx >> 24) & 0xFFU;
    uint32_t max_leaf = 0;
    cpuid_ex(0, 0, &max_leaf, NULL, NULL, NULL);
    if (max_leaf >= 0x1AU) {
        cpuid_ex(0x1A, 0, &eax, &ebx, &ecx, &edx);
        vcpu->core_type = (eax >> 24) & 0xFFU;
    }

    /* Check IA32_FEATURE_CONTROL allows VMX outside SMX */
    uint64_t fc = rdmsr(MSR_IA32_FEATURE_CONTROL);
    if ((fc & FEAT_CTRL_LOCK) && !(fc & FEAT_CTRL_VMX_OUTSIDE_SMX)) {
        return 10;
    }
    if (!(fc & FEAT_CTRL_LOCK)) {
        wrmsr(MSR_IA32_FEATURE_CONTROL, fc | FEAT_CTRL_LOCK | FEAT_CTRL_VMX_OUTSIDE_SMX);
    }

    /* Adjust CR0/CR4 to satisfy VMX fixed0/fixed1 constraints */
    uint64_t orig_cr0 = read_cr0();
    uint64_t orig_cr4 = read_cr4();
    uint64_t cr0 = adjust_cr(orig_cr0, rdmsr(MSR_IA32_VMX_CR0_FIXED0), rdmsr(MSR_IA32_VMX_CR0_FIXED1));
    uint64_t cr4 = adjust_cr(orig_cr4 | CR4_VMXE, rdmsr(MSR_IA32_VMX_CR4_FIXED0), rdmsr(MSR_IA32_VMX_CR4_FIXED1));
    write_cr0(cr0);
    write_cr4(cr4);

    /* Initialize VMXON and VMCS01 revision IDs */
    memset(vcpu->vmxon_va, 0, 4096);
    memset(vcpu->vmcs01_va, 0, 4096);
    *(uint32_t *)vcpu->vmxon_va = vmcs_rev;
    *(uint32_t *)vcpu->vmcs01_va = vmcs_rev;

    if (asm_vmxon(&vcpu->vmxon_pa) != 0) {
        write_cr4(orig_cr4);
        return 11;
    }
    if (asm_vmclear(&vcpu->vmcs01_pa) != 0) {
        asm_vmxoff();
        write_cr4(orig_cr4);
        return 12;
    }
    if (asm_vmptrld(&vcpu->vmcs01_pa) != 0) {
        asm_vmxoff();
        write_cr4(orig_cr4);
        return 13;
    }

    setup_host_gdt_tss_idt(vcpu);

    /* Guest GDTR / IDTR & segment selectors */
    DESC_PTR gdtr, idtr;
    read_gdtr(&gdtr);
    read_idtr(&idtr);
    const uint8_t *gdt = (const uint8_t *)(uintptr_t)gdtr.base;

    uint16_t cs = read_cs();
    uint16_t ss = read_ss();
    uint16_t ds = read_ds();
    uint16_t es = read_es();
    uint16_t fs = read_fs();
    uint16_t gs = read_gs();
    uint16_t ldtr = read_ldtr();
    uint16_t tr = read_tr();

    uint64_t fs_base = rdmsr(MSR_IA32_FS_BASE);
    uint64_t gs_base = rdmsr(MSR_IA32_GS_BASE);
    uint64_t efer = rdmsr(MSR_IA32_EFER);
    uint64_t pat = rdmsr(MSR_IA32_PAT);
    uint64_t rflags = read_rflags();

    /* Guest segment states with UEFI TR==0 / LDTR==0 / SS==0 sanitization */
    vmcs_write(VMCS_GUEST_CS_SELECTOR, cs);
    vmcs_write(VMCS_GUEST_CS_LIMIT, load_segment_limit(cs));
    vmcs_write(VMCS_GUEST_CS_AR_BYTES, seg_ar_from_sel(cs));
    vmcs_write(VMCS_GUEST_CS_BASE, 0);

    if (ss == 0) {
        vmcs_write(VMCS_GUEST_SS_SELECTOR, 0);
        vmcs_write(VMCS_GUEST_SS_LIMIT, 0xFFFFFFFFU);
        vmcs_write(VMCS_GUEST_SS_AR_BYTES, 0xC093U);
        vmcs_write(VMCS_GUEST_SS_BASE, 0);
    } else {
        vmcs_write(VMCS_GUEST_SS_SELECTOR, ss);
        vmcs_write(VMCS_GUEST_SS_LIMIT, load_segment_limit(ss));
        vmcs_write(VMCS_GUEST_SS_AR_BYTES, seg_ar_from_sel(ss));
        vmcs_write(VMCS_GUEST_SS_BASE, gdt_entry_base(gdt, ss));
    }

    vmcs_write(VMCS_GUEST_DS_SELECTOR, ds);
    vmcs_write(VMCS_GUEST_DS_LIMIT, ds ? load_segment_limit(ds) : 0);
    vmcs_write(VMCS_GUEST_DS_AR_BYTES, seg_ar_from_sel(ds));
    vmcs_write(VMCS_GUEST_DS_BASE, ds ? gdt_entry_base(gdt, ds) : 0);

    vmcs_write(VMCS_GUEST_ES_SELECTOR, es);
    vmcs_write(VMCS_GUEST_ES_LIMIT, es ? load_segment_limit(es) : 0);
    vmcs_write(VMCS_GUEST_ES_AR_BYTES, seg_ar_from_sel(es));
    vmcs_write(VMCS_GUEST_ES_BASE, es ? gdt_entry_base(gdt, es) : 0);

    vmcs_write(VMCS_GUEST_FS_SELECTOR, fs);
    vmcs_write(VMCS_GUEST_FS_LIMIT, fs ? load_segment_limit(fs) : 0);
    vmcs_write(VMCS_GUEST_FS_AR_BYTES, seg_ar_from_sel(fs));
    vmcs_write(VMCS_GUEST_FS_BASE, fs_base);

    vmcs_write(VMCS_GUEST_GS_SELECTOR, gs);
    vmcs_write(VMCS_GUEST_GS_LIMIT, gs ? load_segment_limit(gs) : 0);
    vmcs_write(VMCS_GUEST_GS_AR_BYTES, seg_ar_from_sel(gs));
    vmcs_write(VMCS_GUEST_GS_BASE, gs_base);

    if (ldtr == 0) {
        vmcs_write(VMCS_GUEST_LDTR_SELECTOR, 0);
        vmcs_write(VMCS_GUEST_LDTR_LIMIT, 0);
        vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, 0x10000U);
        vmcs_write(VMCS_GUEST_LDTR_BASE, 0);
    } else {
        vmcs_write(VMCS_GUEST_LDTR_SELECTOR, ldtr);
        vmcs_write(VMCS_GUEST_LDTR_LIMIT, load_segment_limit(ldtr));
        vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, seg_ar_from_sel(ldtr));
        vmcs_write(VMCS_GUEST_LDTR_BASE, gdt_entry_base(gdt, ldtr));
    }

    if (tr == 0) {
        /* Intel VT-x requires usable 64-bit Busy TSS even if UEFI left STR == 0. */
        vmcs_write(VMCS_GUEST_TR_SELECTOR, 0);
        vmcs_write(VMCS_GUEST_TR_LIMIT, 0x67U);
        vmcs_write(VMCS_GUEST_TR_AR_BYTES, 0x008BU);
        vmcs_write(VMCS_GUEST_TR_BASE, 0);
    } else {
        uint32_t tr_ar = seg_ar_from_sel(tr);
        if ((tr_ar & 0x10000U) || (tr_ar & 0xFU) != 0xBU) {
            tr_ar = 0x008BU;
        }
        vmcs_write(VMCS_GUEST_TR_SELECTOR, tr);
        vmcs_write(VMCS_GUEST_TR_LIMIT, load_segment_limit(tr));
        vmcs_write(VMCS_GUEST_TR_AR_BYTES, tr_ar);
        vmcs_write(VMCS_GUEST_TR_BASE, gdt_entry_base(gdt, tr));
    }

    vmcs_write(VMCS_GUEST_GDTR_BASE, gdtr.base);
    vmcs_write(VMCS_GUEST_GDTR_LIMIT, gdtr.limit);
    vmcs_write(VMCS_GUEST_IDTR_BASE, idtr.base);
    vmcs_write(VMCS_GUEST_IDTR_LIMIT, idtr.limit);

    vmcs_write(VMCS_GUEST_CR0, cr0);
    vmcs_write(VMCS_GUEST_CR3, read_cr3());
    vmcs_write(VMCS_GUEST_CR4, cr4);
    vmcs_write(VMCS_GUEST_DR7, read_dr7());
    vmcs_write(VMCS_GUEST_RSP, guest_rsp);
    vmcs_write(VMCS_GUEST_RIP, guest_rip);
    vmcs_write(VMCS_GUEST_RFLAGS, rflags);

    vmcs_write(VMCS_VMCS_LINK_POINTER, 0xFFFFFFFFFFFFFFFFULL);
    vmcs_write(VMCS_GUEST_IA32_DEBUGCTL, rdmsr(MSR_IA32_DEBUGCTL));
    vmcs_write(VMCS_GUEST_IA32_PAT, pat);
    vmcs_write(VMCS_GUEST_IA32_EFER, efer);
    vmcs_write(VMCS_GUEST_SYSENTER_CS, rdmsr(MSR_IA32_SYSENTER_CS));
    vmcs_write(VMCS_GUEST_SYSENTER_ESP, rdmsr(MSR_IA32_SYSENTER_ESP));
    vmcs_write(VMCS_GUEST_SYSENTER_EIP, rdmsr(MSR_IA32_SYSENTER_EIP));
    vmcs_write(VMCS_GUEST_INTERRUPTIBILITY_INFO, 0);
    vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
    vmcs_write(VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
    bool use_preempt = (!hv->preempt_bsp_only || vcpu->cpu_id == 0);
    if (use_preempt) {
        vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);
    }

    /* Host state (private 1TB CR3 + private GDT/TSS/IDT + 16KB Host stack) */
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
    uint64_t host_cr4 = adjust_cr(cr4 | (has_xsave ? CR4_OSXSAVE : 0ULL),
                                  rdmsr(MSR_IA32_VMX_CR4_FIXED0),
                                  rdmsr(MSR_IA32_VMX_CR4_FIXED1));
    vmcs_write(VMCS_HOST_CR0, cr0);
    vmcs_write(VMCS_HOST_CR3, hv->host_cr3_pa);
    vmcs_write(VMCS_HOST_CR4, host_cr4);
    vmcs_write(VMCS_HOST_IA32_PAT, pat);
    vmcs_write(VMCS_HOST_IA32_EFER, efer);
    vmcs_write(VMCS_HOST_IA32_SYSENTER_CS, 0);
    vmcs_write(VMCS_HOST_IA32_SYSENTER_ESP, 0);
    vmcs_write(VMCS_HOST_IA32_SYSENTER_EIP, 0);
    vmcs_write(VMCS_HOST_RSP, vcpu->host_stack_top - 48ULL);
    vmcs_write(VMCS_HOST_RIP, (uint64_t)(uintptr_t)asm_vmx_vmexit_entry);

    /* Controls (using TRUE MSRs confirmed on Arrow Lake-HX) */
    uint64_t basic = rdmsr(MSR_IA32_VMX_BASIC);
    bool use_true = ((basic & VMX_BASIC_TRUE_CTLS) != 0);

    uint32_t pin_desired = (use_preempt ? PIN_BASED_PREEMPTION_TIMER : 0U) |
                           PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS;
    uint32_t pin_ctl = adjust_vmx_ctl(
        pin_desired,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS));
    if (!(pin_ctl & PIN_BASED_NMI_EXITING)) {
        pin_ctl &= ~PIN_BASED_VIRTUAL_NMIS;
    }
    vcpu->virtual_nmis_enabled = ((pin_ctl & (PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS)) ==
                                  (PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS)) ? 1U : 0U;
    uint64_t proc_ctls_msr = rdmsr(use_true ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS);
    vcpu->proc_ctls_msr = proc_ctls_msr;
    uint32_t proc_desired = CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_ACTIVATE_SECONDARY;
    if (hv->keep_ap_awake_pre_sipi && vcpu->cpu_id > 0) {
        proc_desired |= CPU_BASED_MWAIT_EXITING | CPU_BASED_HLT_EXITING;
    } else if (vcpu->cpu_id == 0 && hv->wdt_armed) {
        proc_desired |= CPU_BASED_MWAIT_EXITING | CPU_BASED_HLT_EXITING;
    }
    uint32_t proc_ctl = adjust_vmx_ctl(proc_desired, proc_ctls_msr);
    uint32_t proc2_ctl = adjust_vmx_ctl(
        SECONDARY_ENABLE_EPT | SECONDARY_ENABLE_RDTSCP | SECONDARY_ENABLE_VPID |
        SECONDARY_UNRESTRICTED_GUEST | SECONDARY_ENABLE_INVPCID | SECONDARY_ENABLE_XSAVES |
        SECONDARY_ENABLE_USER_WAIT_PAUSE,
        rdmsr(MSR_IA32_VMX_PROCBASED_CTLS2));
    uint32_t exit_ctl = adjust_vmx_ctl(
        VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_SAVE_IA32_PAT | VM_EXIT_LOAD_IA32_PAT |
        VM_EXIT_SAVE_IA32_EFER | VM_EXIT_LOAD_IA32_EFER |
        (use_preempt ? VM_EXIT_SAVE_PREEMPTION_TIMER : 0U),
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS));
    uint32_t entry_ctl = adjust_vmx_ctl(
        VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_PAT | VM_ENTRY_LOAD_IA32_EFER,
        rdmsr(use_true ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS));

    vmcs_write(VMCS_PIN_BASED_VM_EXEC_CONTROL, pin_ctl);
    vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, proc_ctl);
    vmcs_write(VMCS_SECONDARY_VM_EXEC_CONTROL, proc2_ctl);
    vmcs_write(VMCS_VM_EXIT_CONTROLS, exit_ctl);
    vmcs_write(VMCS_VM_ENTRY_CONTROLS, entry_ctl);

    vmcs_write(VMCS_EXCEPTION_BITMAP, 0);
    vmcs_write(VMCS_PAGE_FAULT_ERROR_CODE_MASK, 0);
    vmcs_write(VMCS_PAGE_FAULT_ERROR_CODE_MATCH, 0);
    vmcs_write(VMCS_CR3_TARGET_COUNT, 0);
    vmcs_write(VMCS_VM_EXIT_MSR_STORE_COUNT, 0);
    vmcs_write(VMCS_VM_EXIT_MSR_LOAD_COUNT, 0);
    vmcs_write(VMCS_VM_ENTRY_MSR_LOAD_COUNT, 0);
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, 0);

    vmcs_write(VMCS_MSR_BITMAP, hv->msr_bitmap_pa);
    vmcs_write(VMCS_EPT_POINTER, hv->eptp);
    vmcs_write(VMCS_VPID, (uint64_t)(vcpu->cpu_id + 1U));
    vmcs_write(VMCS_TSC_OFFSET, 0);

    /* Mask CR0 fixed0 (minus PE/PG for unrestricted guest) and CR4.VMXE. */
    uint64_t cr0_fixed0_urg = rdmsr(MSR_IA32_VMX_CR0_FIXED0) & ~(CR0_PE | CR0_PG);
    vmcs_write(VMCS_CR0_GUEST_HOST_MASK, cr0_fixed0_urg);
    vmcs_write(VMCS_CR0_READ_SHADOW, orig_cr0);
    vmcs_write(VMCS_CR4_GUEST_HOST_MASK, CR4_VMXE);
    vmcs_write(VMCS_CR4_READ_SHADOW, orig_cr4 & ~CR4_VMXE);

    INVEPT_DESC ed = { hv->eptp, 0 };
    asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
    INVVPID_DESC vd = { 0, 0 };
    asm_invvpid(INVVPID_TYPE_ALL_CONTEXTS, &vd);

    vcpu->local_ept_gen = __atomic_load_n(&hv->ept_gen, __ATOMIC_ACQUIRE);
    vcpu->subverted = 1;
    vcpu->dbc_owner = (vcpu->cpu_id == 0) ? 1U : 0U;
    return 0;
}

int hv_subvert_cpu(HV_GLOBAL *hv, uint32_t cpu_id) {
    if (!hv || !hv->initialized || cpu_id >= HV_MAX_CPUS) {
        return -1;
    }
    HV_VCPU *vcpu = &hv->vcpus[cpu_id];
    vcpu->hv = hv;
    vcpu->cpu_id = cpu_id;
    int rc = asm_vmx_launch_cpu(vcpu);
    if (rc != 0) {
        vcpu->subverted = 0;
    }
    return rc;
}

DEVIRT_STATE *hv_get_devirt_state(HV_VCPU *vcpu) {
    return &vcpu->devirt;
}

static void record_fault_and_maybe_reset(HV_VCPU *vcpu, uint32_t tag, uint32_t reason,
                                         uint32_t err, uint64_t rip, uint64_t gpa,
                                         bool reset_always_if_no_dbc) {
    HV_GLOBAL *hv = vcpu ? vcpu->hv : NULL;
    if (vcpu) vcpu->triple_faulted = 1;
    if (!hv) return;
    hv->fault_latched = 1;
    hv->fault_cpu = vcpu->cpu_id;
    hv->fault_reason = reason;
    hv->fault_err = err;
    hv->fault_rip = rip;
    hv->fault_gpa = gpa;
    if (hv->boot_diag_bar) {
        hv_draw_fault_banner(hv, tag, vcpu->cpu_id, reason, err, rip, gpa);
    }
    if (hv->wdt_armed || (reset_always_if_no_dbc && !hv->dbc_active)) {
        hv_do_reset(hv, hv->wdt_reset_mode);
    }
}

void hv_vmresume_fail(HV_VCPU *vcpu) {
    if (vcpu && vcpu->hv) {
        uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
        uint32_t err = (uint32_t)vmcs_read(VMCS_VM_INSTRUCTION_ERROR);
        record_fault_and_maybe_reset(vcpu, 0xAAU, vcpu->last_exit_reason, err, rip, 0, false);
    }
}

void hv_host_exception_fault(HV_VCPU *vcpu) {
    if (vcpu && vcpu->hv) {
        record_fault_and_maybe_reset(vcpu, 0xBBU, vcpu->last_exit_reason, 0, vcpu->last_rip, 0, false);
    }
}

static inline uint32_t guest_cpl(void) {
    if (!(vmcs_read(VMCS_GUEST_CR0) & CR0_PE)) {
        return 0U;
    }
    return (uint32_t)((vmcs_read(VMCS_GUEST_SS_AR_BYTES) >> 5) & 3U);
}

static void set_nmi_window_exiting(HV_VCPU *vcpu, bool enable) {
    if (!vcpu->virtual_nmis_enabled) return;
    uint32_t proc_ctl = (uint32_t)vmcs_read(VMCS_CPU_BASED_VM_EXEC_CONTROL);
    uint32_t next = enable ? (proc_ctl | CPU_BASED_NMI_WINDOW_EXITING)
                           : (proc_ctl & ~CPU_BASED_NMI_WINDOW_EXITING);
    if (next != proc_ctl) {
        vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, next);
    }
}

static void hv_maybe_inject_pending_nmi(HV_VCPU *vcpu) {
    if (!vcpu || !vcpu->host_nmi_pending) return;
    uint32_t act = (uint32_t)vmcs_read(VMCS_GUEST_ACTIVITY_STATE);
    if (vcpu->wait_for_sipi || act == GUEST_ACTIVITY_WAIT_FOR_SIPI) {
        return;
    }
    uint32_t intr_info = (uint32_t)vmcs_read(VMCS_VM_ENTRY_INTR_INFO_FIELD);
    if (intr_info & INTR_INFO_VALID) {
        set_nmi_window_exiting(vcpu, true);
        return;
    }
    uint32_t interruptibility = (uint32_t)vmcs_read(VMCS_GUEST_INTERRUPTIBILITY_INFO);
    if (interruptibility & 0x0BU) {
        /* Blocked by STI (bit 0), MOV SS (bit 1), or NMI (bit 3). */
        set_nmi_window_exiting(vcpu, true);
        return;
    }
    if (act == GUEST_ACTIVITY_HLT) {
        vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
    }
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, 2U | INTR_INFO_TYPE_NMI | INTR_INFO_VALID);
    vcpu->host_nmi_pending = 0;
    set_nmi_window_exiting(vcpu, false);
}

static void advance_guest_rip(void) {
    uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
    uint64_t len = vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN);
    vmcs_write(VMCS_GUEST_RIP, rip + len);
}

static void inject_hw_exception(uint32_t vector, bool has_err, uint32_t err) {
    uint32_t info = vector | INTR_INFO_TYPE_HW_EXCEP | INTR_INFO_VALID;
    if (has_err) {
        info |= INTR_INFO_DELIVER_ERRCODE;
        vmcs_write(VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE, err);
    }
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, info);
}

static void reset_ap_state_on_init(HV_VCPU *vcpu) {
    uint64_t cr0_fixed0_urg = rdmsr(MSR_IA32_VMX_CR0_FIXED0) & ~(CR0_PE | CR0_PG);
    uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
    uint64_t cr4_fixed0 = rdmsr(MSR_IA32_VMX_CR4_FIXED0);
    uint64_t cr4_fixed1 = rdmsr(MSR_IA32_VMX_CR4_FIXED1);

    uint64_t init_cr0 = (vmcs_read(VMCS_GUEST_CR0) & 0x60000000ULL) | 0x00000010ULL;
    vmcs_write(VMCS_GUEST_CR0, (init_cr0 | cr0_fixed0_urg) & cr0_fixed1);
    vmcs_write(VMCS_CR0_GUEST_HOST_MASK, cr0_fixed0_urg);
    vmcs_write(VMCS_CR0_READ_SHADOW, init_cr0);
    vmcs_write(VMCS_GUEST_CR3, 0);
    vmcs_write(VMCS_GUEST_CR4, (CR4_VMXE | cr4_fixed0) & cr4_fixed1);
    vmcs_write(VMCS_CR4_GUEST_HOST_MASK, CR4_VMXE);
    vmcs_write(VMCS_CR4_READ_SHADOW, 0);
    vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, 0);
    vmcs_write(VMCS_GUEST_DR7, 0x400ULL);
    vmcs_write(VMCS_GUEST_RFLAGS, 0x2ULL);
    vmcs_write(VMCS_GUEST_RIP, 0xFFF0ULL);
    vmcs_write(VMCS_GUEST_RSP, 0);

    vmcs_write(VMCS_GUEST_CS_SELECTOR, 0xF000U);
    vmcs_write(VMCS_GUEST_CS_BASE, 0xFFFF0000ULL);
    vmcs_write(VMCS_GUEST_CS_LIMIT, 0xFFFFU);
    vmcs_write(VMCS_GUEST_CS_AR_BYTES, 0x009BU);

    vmcs_write(VMCS_GUEST_DS_SELECTOR, 0); vmcs_write(VMCS_GUEST_DS_BASE, 0); vmcs_write(VMCS_GUEST_DS_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_DS_AR_BYTES, 0x0093U);
    vmcs_write(VMCS_GUEST_ES_SELECTOR, 0); vmcs_write(VMCS_GUEST_ES_BASE, 0); vmcs_write(VMCS_GUEST_ES_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_ES_AR_BYTES, 0x0093U);
    vmcs_write(VMCS_GUEST_SS_SELECTOR, 0); vmcs_write(VMCS_GUEST_SS_BASE, 0); vmcs_write(VMCS_GUEST_SS_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_SS_AR_BYTES, 0x0093U);
    vmcs_write(VMCS_GUEST_FS_SELECTOR, 0); vmcs_write(VMCS_GUEST_FS_BASE, 0); vmcs_write(VMCS_GUEST_FS_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_FS_AR_BYTES, 0x0093U);
    vmcs_write(VMCS_GUEST_GS_SELECTOR, 0); vmcs_write(VMCS_GUEST_GS_BASE, 0); vmcs_write(VMCS_GUEST_GS_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_GS_AR_BYTES, 0x0093U);

    vmcs_write(VMCS_GUEST_LDTR_SELECTOR, 0); vmcs_write(VMCS_GUEST_LDTR_BASE, 0); vmcs_write(VMCS_GUEST_LDTR_LIMIT, 0xFFFFU); vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, 0x0082U);
    vmcs_write(VMCS_GUEST_TR_SELECTOR, 0);   vmcs_write(VMCS_GUEST_TR_BASE, 0);   vmcs_write(VMCS_GUEST_TR_LIMIT, 0xFFFFU);   vmcs_write(VMCS_GUEST_TR_AR_BYTES, 0x008BU);
    vmcs_write(VMCS_GUEST_GDTR_BASE, 0); vmcs_write(VMCS_GUEST_GDTR_LIMIT, 0xFFFFU);
    vmcs_write(VMCS_GUEST_IDTR_BASE, 0); vmcs_write(VMCS_GUEST_IDTR_LIMIT, 0xFFFFU);
    vmcs_write(VMCS_GUEST_IA32_EFER, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_CS, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_ESP, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_EIP, 0);
    vmcs_write(VMCS_GUEST_IA32_DEBUGCTL, 0);
    vcpu->nested.l1_cr4_vmxe = 0;
    vcpu->nested.in_l2 = 0;
    vcpu->nested.vmxon = 0;

    uint64_t entry_ctl = vmcs_read(VMCS_VM_ENTRY_CONTROLS);
    vmcs_write(VMCS_VM_ENTRY_CONTROLS, entry_ctl & ~(uint64_t)VM_ENTRY_IA32E_MODE);
    vmcs_write(VMCS_GUEST_INTERRUPTIBILITY_INFO, 0);
    vmcs_write(VMCS_GUEST_PENDING_DBG_EXCEPTIONS, 0);
    vcpu->host_nmi_pending = 0;
    set_nmi_window_exiting(vcpu, false);
    vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_WAIT_FOR_SIPI);
    vcpu->wait_for_sipi = 1;
    invvpid_vcpu(vcpu);
}

static uint32_t build_hv_flags(const HV_GLOBAL *hv) {
    uint32_t f = 0;
    if (hv->vmx_mismatch) f |= OCHV_INFO_VMX_MISMATCH;
    if (hv->txhc_present && hv->txhc_dbc_offset) f |= OCHV_INFO_TXHC_HAS_DBC;
    if (hv->pch_dbc_offset) f |= OCHV_INFO_PCH_HAS_DBC;
    if (hv->tco_found) f |= OCHV_INFO_TCO_FOUND;
    if (hv->tco_locked) f |= OCHV_INFO_TCO_LOCKED;
    if (hv->acpi_reset_ok) f |= OCHV_INFO_ACPI_RESET_OK;
    return f;
}

static void dbc_send_rsp(HV_GLOBAL *hv, uint8_t rsp_cmd, uint16_t seq,
                         const void *payload, uint32_t plen) {
    uint8_t tx[DBC_BUF_SIZE];
    if (sizeof(OCHV_MSG_HDR) + plen > sizeof(tx)) {
        return;
    }
    OCHV_MSG_HDR hdr;
    hdr.magic = OCHV_MAGIC;
    hdr.version = OCHV_PROTO_VER;
    hdr.cmd = rsp_cmd;
    hdr.seq = seq;
    hdr.payload_len = plen;
    memcpy(tx, &hdr, sizeof(hdr));
    if (payload && plen > 0) {
        memcpy(tx + sizeof(hdr), payload, plen);
    }
    xhci_dbc_send(&hv->dbc, tx, (uint32_t)sizeof(hdr) + plen);
}

static void hv_sync_bsp_wdt_intercepts(HV_VCPU *vcpu) {
    if (!vcpu || !vcpu->hv || vcpu->cpu_id != 0 || vcpu->proc_ctls_msr == 0ULL) {
        return;
    }
    uint32_t cur = (uint32_t)vmcs_read(VMCS_CPU_BASED_VM_EXEC_CONTROL);
    uint32_t desired = vcpu->hv->wdt_armed
        ? (cur | CPU_BASED_HLT_EXITING | CPU_BASED_MWAIT_EXITING)
        : (cur & ~(CPU_BASED_HLT_EXITING | CPU_BASED_MWAIT_EXITING));
    uint32_t adj = adjust_vmx_ctl(desired, vcpu->proc_ctls_msr);
    if (adj != cur) {
        vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, adj);
    }
}

void hv_do_reset(const HV_GLOBAL *hv, uint8_t cmd) {
    if (cmd == OCHV_CMD_REBOOT_ACPI && hv && hv->acpi_reset_ok) {
        const ACPI_GAS *reg = &hv->acpi_reset_reg;
        if (reg->AddressSpaceId == ACPI_GAS_SYSTEM_IO && reg->Address != 0) {
            outb((uint16_t)reg->Address, hv->acpi_reset_val);
        } else if (reg->AddressSpaceId == ACPI_GAS_SYSTEM_MEMORY && reg->Address != 0) {
            volatile uint8_t *mmio = (volatile uint8_t *)(uintptr_t)reg->Address;
            *mmio = hv->acpi_reset_val;
            mfence();
        }
        uint64_t khz = hv->tsc_khz ? hv->tsc_khz : 2400000ULL;
        uint64_t wait = khz * 100ULL;
        uint64_t t0 = rdtsc();
        while ((rdtsc() - t0) < wait) {
            cpu_pause();
        }
        hw_reset_cf9(true);
    } else {
        hw_reset_cf9(cmd == OCHV_CMD_REBOOT_COLD);
    }
}

void hv_wdt_tick(HV_GLOBAL *hv) {
    if (!hv) return;
    bool expired = false;
    uint8_t mode = OCHV_CMD_REBOOT_ACPI;
    uint64_t now = rdtsc();
    uint64_t khz = hv->tsc_khz ? hv->tsc_khz : 2400000ULL;
    wdt_lock_acquire(hv);
    if (hv->wdt_armed) {
        if (hv->wdt_deadline_tsc != 0ULL) {
            if (now >= hv->wdt_deadline_tsc) {
                expired = true;
            } else {
                hv->wdt_remaining_ms = (int32_t)((hv->wdt_deadline_tsc - now) / khz);
            }
        } else {
            hv->wdt_remaining_ms -= (int32_t)hv->wdt_tick_ms;
            if (hv->wdt_remaining_ms <= 0) {
                expired = true;
            }
        }
        if (expired) {
            hv->wdt_armed = 0;
            hv->wdt_remaining_ms = 0;
            hv->wdt_deadline_tsc = 0;
            mode = hv->wdt_reset_mode;
        }
    }
    wdt_lock_release(hv);
    if (expired) {
        hv_do_reset(hv, mode);
    }
}

static void hv_wdt_check(HV_VCPU *vcpu) {
    if (!vcpu || !vcpu->hv) return;
    if (vcpu->cpu_id == 0) {
        hv_sync_bsp_wdt_intercepts(vcpu);
    }
    if (!vcpu->hv->wdt_armed) {
        return;
    }
    hv_wdt_tick(vcpu->hv);
}

static void hv_handle_dbc_frame(HV_GLOBAL *hv, const uint8_t *rx, uint32_t len) {
    if (len < sizeof(OCHV_MSG_HDR)) return;
    OCHV_MSG_HDR hdr;
    memcpy(&hdr, rx, sizeof(hdr));
    if (hdr.magic != OCHV_MAGIC) {
        OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_BAD_MAGIC, 0 };
        dbc_send_rsp(hv, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
        return;
    }
    if (hdr.version != OCHV_PROTO_VER) {
        OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_BAD_VER, 0 };
        dbc_send_rsp(hv, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
        return;
    }

    const uint8_t *pl = rx + sizeof(hdr);
    uint32_t pl_avail = len - (uint32_t)sizeof(hdr);

    switch (hdr.cmd) {
        case OCHV_CMD_PING: {
            uint64_t nonce = 0;
            if (pl_avail >= 8) memcpy(&nonce, pl, 8);
            OCHV_PONG_PAYLOAD pong;
            memset(&pong, 0, sizeof(pong));
            pong.mode = OCHV_MODE_HYPERVISOR;
            pong.dbc_port = (uint8_t)((hv->dbc.last_dcst & DBC_ST_PORT_MASK) >> DBC_ST_PORT_SHIFT);
            pong.core_count = (uint16_t)hv->cpu_count;
            pong.flags = build_hv_flags(hv);
            pong.uptime_tsc = rdtsc();
            pong.echo_nonce = nonce;
            dbc_send_rsp(hv, OCHV_RSP_PONG, hdr.seq, &pong, sizeof(pong));
            break;
        }
        case OCHV_CMD_GET_INFO: {
            OCHV_INFO_PAYLOAD info;
            memset(&info, 0, sizeof(info));
            info.mode = OCHV_MODE_HYPERVISOR;
            info.p_core_count = (uint8_t)hv->p_core_count;
            info.e_core_count = (uint8_t)hv->e_core_count;
            info.total_cores = (uint8_t)hv->cpu_count;
            info.flags = build_hv_flags(hv);
            info.bsp_feature_control = hv->bsp_feature_control;
            info.bsp_vmx_basic = hv->bsp_vmx_basic;
            info.bsp_vmx_ept_vpid = hv->bsp_vmx_ept_vpid;
            info.bsp_vmx_procbased2 = hv->bsp_vmx_proc2;
            info.bsp_vmx_misc = hv->bsp_vmx_misc;
            info.txhc_dbc_offset = hv->txhc_dbc_offset;
            info.pch_dbc_offset = hv->pch_dbc_offset;
            info.tco_base = hv->tco_base;
            info.tco1_cnt = hv->tco1_cnt;
            info.acpi_reset_addr = hv->acpi_reset_reg.Address;
            info.acpi_reset_space = hv->acpi_reset_reg.AddressSpaceId;
            info.acpi_reset_val = hv->acpi_reset_val;
            dbc_send_rsp(hv, OCHV_RSP_INFO, hdr.seq, &info, sizeof(info));
            break;
        }
        case OCHV_CMD_DUMP_CPUS: {
            uint8_t buf[DBC_BUF_SIZE - sizeof(OCHV_MSG_HDR)];
            uint8_t start = 0;
            if (pl_avail >= 1) start = pl[0];
            uint8_t total = (uint8_t)((hv->cpu_count <= HV_MAX_CPUS) ? hv->cpu_count : HV_MAX_CPUS);
            uint8_t max_fit = (uint8_t)((sizeof(buf) - sizeof(OCHV_DUMP_HDR)) / sizeof(OCHV_CPU_SNAP));
            uint8_t count = (start < total) ? (uint8_t)(total - start) : 0;
            if (count > max_fit) count = max_fit;

            OCHV_DUMP_HDR dh;
            dh.total_cpus = total;
            dh.start_idx = start;
            dh.count = count;
            dh.mode = OCHV_MODE_HYPERVISOR;
            dh.flags = build_hv_flags(hv);
            memcpy(buf, &dh, sizeof(dh));

            for (uint8_t i = 0; i < count; i++) {
                HV_VCPU *vc = &hv->vcpus[start + i];
                OCHV_CPU_SNAP snap;
                snap.cpu_id = (uint8_t)vc->cpu_id;
                snap.apic_id = (uint8_t)vc->apic_id;
                snap.core_type = (uint8_t)vc->core_type;
                snap.state_flags =
                    (vc->subverted ? OCHV_CPU_STATE_SUBVERTED : 0U) |
                    (vc->triple_faulted ? OCHV_CPU_STATE_TRIPLE_FAULT : 0U) |
                    (vc->wait_for_sipi ? OCHV_CPU_STATE_WAIT_SIPI : 0U) |
                    (vc->dbc_owner ? OCHV_CPU_STATE_DBC_OWNER : 0U);
                snap.last_exit_reason = vc->last_exit_reason;
                snap.rip = vc->last_rip;
                snap.rsp = vc->last_rsp;
                snap.cr3 = vc->last_cr3;
                snap.rflags = vc->last_rflags;
                snap.preempt_exits = vc->preempt_exits;
                snap.total_exits = vc->total_exits;
                memcpy(buf + sizeof(dh) + (size_t)i * sizeof(snap), &snap, sizeof(snap));
            }
            dbc_send_rsp(hv, OCHV_RSP_DUMP_CPUS, hdr.seq, buf,
                         (uint32_t)(sizeof(dh) + (size_t)count * sizeof(OCHV_CPU_SNAP)));
            break;
        }
        case OCHV_CMD_REBOOT_WARM:
        case OCHV_CMD_REBOOT_COLD:
        case OCHV_CMD_REBOOT_ACPI: {
            OCHV_ACK_PAYLOAD ack = { hdr.cmd, 0, 0 };
            dbc_send_rsp(hv, OCHV_RSP_ACK, hdr.seq, &ack, sizeof(ack));
            /* Spin ~50ms in Ring -1 so the Bulk IN ACK finishes before reset. */
            uint64_t t0 = rdtsc();
            while ((rdtsc() - t0) < 150000000ULL) {
                cpu_pause();
            }
            hv_do_reset(hv, hdr.cmd);
            break;
        }
        default: {
            OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_UNKNOWN_CMD, 0 };
            dbc_send_rsp(hv, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
            break;
        }
    }
}

static void hv_poll_dbc_once(HV_GLOBAL *hv) {
    if (!hv->dbc_active) return;
    uint8_t rx[DBC_BUF_SIZE];
    uint32_t rx_len = 0;
    uint32_t ev = xhci_dbc_poll(&hv->dbc, rx, sizeof(rx), &rx_len);
    if ((ev & DBC_POLL_RX_DATA) && rx_len > 0) {
        hv_handle_dbc_frame(hv, rx, rx_len);
    }
}

int hv_start_ring_minus1_dbc(HV_GLOBAL *hv) {
    if (!hv || !hv->txhc_present || hv->txhc_bar0 == 0 || hv->txhc_dbc_offset == 0 || !hv->dbc_dma_va) {
        return -1;
    }
    int rc = xhci_dbc_init(&hv->dbc, hv->txhc_bar0, hv->txhc_dbc_offset,
                           hv->dbc_dma_va, hv->dbc_dma_pa, DBC_DMA_MIN_BYTES);
    if (rc != 0) {
        return rc;
    }
    hv->dbc_active = 1;
    return 0;
}

void hv_stop_ring_minus1_dbc(HV_GLOBAL *hv) {
    if (!hv || !hv->dbc_active) return;
    xhci_dbc_stop(&hv->dbc);
    hv->dbc_active = 0;
}

static void snapshot_vcpu(HV_VCPU *vcpu, uint32_t reason) {
    vcpu->last_exit_reason = reason;
    vcpu->last_rip = vmcs_read(VMCS_GUEST_RIP);
    vcpu->last_rsp = vmcs_read(VMCS_GUEST_RSP);
    vcpu->last_cr3 = vmcs_read(VMCS_GUEST_CR3);
    vcpu->last_rflags = vmcs_read(VMCS_GUEST_RFLAGS);
}

static int hv_vmexit_dispatch(HV_VCPU *vcpu, GUEST_REGS *regs, uint32_t reason) {
    HV_GLOBAL *hv = vcpu->hv;
    if (hv->wdt_armed && hv->wdt_deadline_tsc != 0ULL && rdtsc() >= hv->wdt_deadline_tsc) {
        hv_wdt_check(vcpu);
    }
    if (reason != EXIT_REASON_INIT_SIGNAL &&
        reason != EXIT_REASON_SIPI_SIGNAL &&
        reason != EXIT_REASON_TRIPLE_FAULT) {
        uint32_t idt_vec = (uint32_t)vmcs_read(VMCS_IDT_VECTORING_INFO);
        if (idt_vec & INTR_INFO_VALID) {
            uint32_t vtype = (idt_vec >> 8) & 7U;
            uint32_t clean = idt_vec & ~(1U << 12);
            vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, clean);
            if (idt_vec & INTR_INFO_DELIVER_ERRCODE) {
                vmcs_write(VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE, vmcs_read(VMCS_IDT_VECTORING_ERR_CODE));
            }
            if (vtype == 4U || vtype == 5U || vtype == 6U) {
                vmcs_write(VMCS_VM_ENTRY_INSTRUCTION_LEN, vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN));
            }
        }
    }

    switch (reason) {
        case EXIT_REASON_EXCEPTION_NMI: {
            uint32_t info = (uint32_t)vmcs_read(VMCS_VM_EXIT_INTR_INFO);
            if (info & INTR_INFO_VALID) {
                uint32_t vtype = (info >> 8) & 7U;
                if (vtype == 2U) {
                    vcpu->host_nmi_pending = 1;
                    vcpu->nmi_exits++;
                    return VMEXIT_RESUME;
                }
                uint32_t clean = info & ~(1U << 12);
                vmcs_write(VMCS_VM_ENTRY_INTR_INFO_FIELD, clean);
                if (info & INTR_INFO_DELIVER_ERRCODE) {
                    vmcs_write(VMCS_VM_ENTRY_EXCEPTION_ERROR_CODE, vmcs_read(VMCS_VM_EXIT_INTR_ERR_CODE));
                }
                if (vtype == 4U || vtype == 5U || vtype == 6U) {
                    vmcs_write(VMCS_VM_ENTRY_INSTRUCTION_LEN, vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN));
                }
            }
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_NMI_WINDOW:
            set_nmi_window_exiting(vcpu, false);
            return VMEXIT_RESUME;

        case EXIT_REASON_EXT_INT:
            return VMEXIT_RESUME;

        case EXIT_REASON_PREEMPTION_TIMER: {
            vcpu->preempt_exits++;
            vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);
            if (vcpu->dbc_owner) {
                hv_wdt_check(vcpu);
                hv_poll_dbc_once(hv);
                if (hv->boot_diag_bar && !hv->fault_latched) {
                    uint32_t n = hv->cpu_count;
                    if (n > HV_MAX_CPUS) n = HV_MAX_CPUS;
                    bool all_up = (n > 1U);
                    for (uint32_t i = 1U; i < n; i++) {
                        if (hv->vcpus[i].sipi_exits == 0U || hv->vcpus[i].cr_exits == 0U) {
                            all_up = false;
                            break;
                        }
                    }
                    if (all_up) {
                        hv->boot_diag_bar = 0;
                    } else if (vcpu->preempt_exits == 80U ||
                               vcpu->preempt_exits == 140U ||
                               vcpu->preempt_exits == 160U) {
                        hv_draw_boot_status_bar(hv);
                        if (vcpu->preempt_exits >= 160U) {
                            hv->boot_diag_bar = 0;
                        }
                    }
                }
            }
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_CPUID: {
            uint32_t leaf = (uint32_t)regs->rax;
            uint32_t sub = (uint32_t)regs->rcx;
            if (leaf == OCHV_CPUID_LEAF) {
                regs->rax = 0x5648434FULL; /* "OCHV" */
                regs->rbx = 0x48353532ULL; /* "255H" */
                regs->rcx = 0x00000058ULL; /* "X" */
                regs->rdx = (uint64_t)vcpu->cpu_id;
            } else {
                uint32_t eax, ebx, ecx, edx;
                cpuid_ex(leaf, sub, &eax, &ebx, &ecx, &edx);
                if (leaf == 1) {
                    if (!hv->nested_enabled) {
                        /* Hide VMX when Nested VT-x is off. */
                        ecx &= ~(1U << 5);
                    }
                    /* Mirror Guest CR4.OSXSAVE rather than Host CR4.OSXSAVE. */
                    if (vmcs_read(VMCS_GUEST_CR4) & CR4_OSXSAVE) {
                        ecx |= (1U << 27);
                    } else {
                        ecx &= ~(1U << 27);
                    }
                }
                regs->rax = eax;
                regs->rbx = ebx;
                regs->rcx = ecx;
                regs->rdx = edx;
            }
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_VMCALL: {
            if (regs->rax == OCHV_HC_MAGIC) {
                uint64_t cmd = regs->rcx;
                if (cmd == OCHV_HC_PING) {
                    regs->rax = 0x474E4F50ULL; /* "PONG" */
                    regs->rbx = (uint64_t)vcpu->cpu_id;
                    regs->rcx = (uint64_t)vcpu->preempt_exits;
                    regs->rdx = (uint64_t)vcpu->total_exits;
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                } else if (cmd == OCHV_HC_DEVIRT) {
                    if (guest_cpl() != 0U) {
                        inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                        return VMEXIT_RESUME;
                    }
                    uint64_t len = vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN);
                    vcpu->devirt.rip = vmcs_read(VMCS_GUEST_RIP) + len;
                    vcpu->devirt.rsp = vmcs_read(VMCS_GUEST_RSP);
                    vcpu->devirt.rflags = vmcs_read(VMCS_GUEST_RFLAGS);
                    vcpu->devirt.cr3 = vmcs_read(VMCS_GUEST_CR3);
                    vcpu->devirt.cr4 = vmcs_read(VMCS_CR4_READ_SHADOW) & ~CR4_VMXE;
                    vcpu->devirt.fs_base = vmcs_read(VMCS_GUEST_FS_BASE);
                    vcpu->devirt.gs_base = vmcs_read(VMCS_GUEST_GS_BASE);
                    vcpu->devirt.gdtr_limit = (uint16_t)vmcs_read(VMCS_GUEST_GDTR_LIMIT);
                    vcpu->devirt.gdtr_base = vmcs_read(VMCS_GUEST_GDTR_BASE);
                    vcpu->devirt.idtr_limit = (uint16_t)vmcs_read(VMCS_GUEST_IDTR_LIMIT);
                    vcpu->devirt.idtr_base = vmcs_read(VMCS_GUEST_IDTR_BASE);
                    vcpu->devirt.cs_sel = (uint16_t)vmcs_read(VMCS_GUEST_CS_SELECTOR);
                    vcpu->devirt.ss_sel = (uint16_t)vmcs_read(VMCS_GUEST_SS_SELECTOR);
                    vcpu->devirt.ds_sel = (uint16_t)vmcs_read(VMCS_GUEST_DS_SELECTOR);
                    vcpu->devirt.es_sel = (uint16_t)vmcs_read(VMCS_GUEST_ES_SELECTOR);
                    vcpu->devirt.fs_sel = (uint16_t)vmcs_read(VMCS_GUEST_FS_SELECTOR);
                    vcpu->devirt.gs_sel = (uint16_t)vmcs_read(VMCS_GUEST_GS_SELECTOR);
                    vcpu->subverted = 0;
                    regs->rax = 0;
                    return VMEXIT_DEVIRT;
                } else if (cmd == OCHV_HC_REBOOT) {
                    hv_do_reset(hv, (uint8_t)regs->rdx);
                } else if (cmd == OCHV_HC_PROTECT) {
                    if (guest_cpl() != 0U) {
                        inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                        return VMEXIT_RESUME;
                    }
                    /* Keep EfiReservedMemoryType readable in EPT01; only hide TXHC if DbC is active. */
                    if (hv->txhc_present && hv->txhc_bar0 && hv->dbc_active) {
                        if (hv_ept_set_range(hv, hv->txhc_bar0, 0x10000ULL, 0) == 0) {
                            hv->txhc_hidden_in_ept = 1;
                        }
                    }
                    regs->rax = 0;
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                } else if (cmd == OCHV_HC_WDT_ARM) {
                    uint64_t raw_ms = regs->rdx;
                    uint8_t mode = (uint8_t)regs->rbx;
                    if (raw_ms < 1000ULL) raw_ms = 1000ULL;
                    if (raw_ms > 600000ULL) raw_ms = 600000ULL;
                    uint32_t ms = (uint32_t)raw_ms;
                    uint64_t khz = hv->tsc_khz ? hv->tsc_khz : 2400000ULL;
                    wdt_lock_acquire(hv);
                    hv->wdt_timeout_ms = ms;
                    hv->wdt_remaining_ms = (int32_t)ms;
                    hv->wdt_deadline_tsc = rdtsc() + (uint64_t)ms * khz;
                    if (mode == OCHV_CMD_REBOOT_WARM || mode == OCHV_CMD_REBOOT_COLD ||
                        mode == OCHV_CMD_REBOOT_ACPI) {
                        hv->wdt_reset_mode = mode;
                    }
                    hv->wdt_armed = 1;
                    wdt_lock_release(hv);
                    hv_sync_bsp_wdt_intercepts(vcpu);
                    regs->rax = 0;
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                } else if (cmd == OCHV_HC_WDT_PET) {
                    int32_t rem = 0;
                    uint64_t khz = hv->tsc_khz ? hv->tsc_khz : 2400000ULL;
                    wdt_lock_acquire(hv);
                    if (hv->wdt_armed) {
                        hv->wdt_remaining_ms = (int32_t)hv->wdt_timeout_ms;
                        hv->wdt_deadline_tsc = rdtsc() + (uint64_t)hv->wdt_timeout_ms * khz;
                        hv->wdt_pet_count++;
                    }
                    rem = hv->wdt_remaining_ms;
                    wdt_lock_release(hv);
                    regs->rax = 0;
                    regs->rbx = (uint64_t)(rem > 0 ? rem : 0);
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                } else if (cmd == OCHV_HC_WDT_DISARM) {
                    wdt_lock_acquire(hv);
                    hv->wdt_armed = 0;
                    hv->wdt_remaining_ms = 0;
                    hv->wdt_deadline_tsc = 0;
                    hv->boot_diag_bar = 0;
                    wdt_lock_release(hv);
                    hv_sync_bsp_wdt_intercepts(vcpu);
                    regs->rax = 0;
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                } else if (cmd == OCHV_HC_WDT_STATUS) {
                    uint8_t armed, rmode;
                    int32_t rem;
                    uint32_t pets;
                    uint64_t khz = hv->tsc_khz ? hv->tsc_khz : 2400000ULL;
                    uint64_t now = rdtsc();
                    wdt_lock_acquire(hv);
                    armed = hv->wdt_armed;
                    rmode = hv->wdt_reset_mode;
                    if (armed && hv->wdt_deadline_tsc != 0ULL) {
                        rem = (hv->wdt_deadline_tsc > now)
                            ? (int32_t)((hv->wdt_deadline_tsc - now) / khz) : 0;
                        hv->wdt_remaining_ms = rem;
                    } else {
                        rem = hv->wdt_remaining_ms;
                    }
                    pets = hv->wdt_pet_count;
                    wdt_lock_release(hv);
                    regs->rax = (uint64_t)armed | ((uint64_t)rmode << 8);
                    regs->rbx = (uint64_t)(rem > 0 ? rem : 0);
                    regs->rcx = (uint64_t)pets;
                    regs->rdx = (uint64_t)vcpu->nested.nested_entries |
                                ((uint64_t)vcpu->nested.nested_exits << 32);
                    advance_guest_rip();
                    return VMEXIT_RESUME;
                }
            }
            inject_hw_exception(INTR_INFO_VECTOR_UD, false, 0);
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_MSR_READ: {
            if (guest_cpl() != 0U) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            uint32_t msr = (uint32_t)regs->rcx;
            uint64_t val = 0;
            if (nested_read_vmx_msr(vcpu, msr, &val)) {
                regs->rax = (uint32_t)val;
                regs->rdx = (uint32_t)(val >> 32);
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            if (msr == MSR_IA32_FEATURE_CONTROL) {
                /* Report locked with VMX outside SMX cleared while Nested VT-x is off. */
                val = rdmsr(msr) & ~(FEAT_CTRL_VMX_OUTSIDE_SMX | FEAT_CTRL_VMX_INSIDE_SMX);
            } else if (msr >= MSR_IA32_VMX_BASIC && msr <= MSR_IA32_VMX_PROCBASED_CTLS3) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            } else {
                val = rdmsr(msr);
            }
            regs->rax = (uint32_t)val;
            regs->rdx = (uint32_t)(val >> 32);
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_MSR_WRITE: {
            if (guest_cpl() != 0U) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            uint32_t msr = (uint32_t)regs->rcx;
            uint64_t val = ((uint64_t)(uint32_t)regs->rdx << 32) | (uint32_t)regs->rax;
            if (msr == MSR_IA32_FEATURE_CONTROL) {
                if (nested_write_feature_control(vcpu, val)) {
                    advance_guest_rip();
                } else {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                }
                return VMEXIT_RESUME;
            }
            if (msr >= MSR_IA32_VMX_BASIC && msr <= MSR_IA32_VMX_PROCBASED_CTLS3) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            if (is_mtrr_msr(msr)) {
                if (msr >= MSR_IA32_MTRR_PHYSBASE0 && msr <= 0x21FU) {
                    uint32_t idx = (msr - MSR_IA32_MTRR_PHYSBASE0) >> 1;
                    uint32_t vcnt = (uint32_t)(rdmsr(MSR_IA32_MTRRCAP) & 0xFFU);
                    if (idx >= vcnt) {
                        inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                        return VMEXIT_RESUME;
                    }
                }
                if (!is_valid_mtrr_write(hv, msr, val)) {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                    return VMEXIT_RESUME;
                }
                wrmsr(msr, val);
                if (msr == MSR_IA32_MTRR_DEF_TYPE) {
                    hv_sync_ept01_mtrrs(hv);
                } else if (rdmsr(MSR_IA32_MTRR_DEF_TYPE) & (1ULL << 11)) {
                    if (msr >= MSR_IA32_MTRR_PHYSBASE0 && msr <= 0x21FU) {
                        uint32_t mask_msr = MSR_IA32_MTRR_PHYSMASK0 +
                                            ((msr - MSR_IA32_MTRR_PHYSBASE0) & ~1U);
                        if ((msr & 1U) == 1U || (rdmsr(mask_msr) & (1ULL << 11))) {
                            hv_sync_ept01_mtrrs(hv);
                        }
                    } else {
                        hv_sync_ept01_mtrrs(hv);
                    }
                }
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            wrmsr(msr, val);
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_CR_ACCESS: {
            vcpu->cr_exits++;
            if (guest_cpl() != 0U) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            uint64_t qual = vmcs_read(VMCS_EXIT_QUALIFICATION);
            uint32_t cr_num = (uint32_t)(qual & 0xFU);
            uint32_t access_type = (uint32_t)((qual >> 4) & 3U);
            uint32_t reg_idx = (uint32_t)((qual >> 8) & 0xFU);
            uint64_t *gpr_ptrs[16] = {
                &regs->rax, &regs->rcx, &regs->rdx, &regs->rbx,
                NULL,       &regs->rbp, &regs->rsi, &regs->rdi,
                &regs->r8,  &regs->r9,  &regs->r10, &regs->r11,
                &regs->r12, &regs->r13, &regs->r14, &regs->r15
            };

            if ((cr_num == 0 || cr_num == 4) && access_type == 0) {
                uint64_t val = (reg_idx == 4) ? vmcs_read(VMCS_GUEST_RSP) : *gpr_ptrs[reg_idx];
                if (!(vmcs_read(VMCS_VM_ENTRY_CONTROLS) & VM_ENTRY_IA32E_MODE) ||
                    !(vmcs_read(VMCS_GUEST_CS_AR_BYTES) & (1U << 13))) {
                    val &= 0xFFFFFFFFULL;
                }
                if (cr_num == 0) {
                    if ((val >> 32) != 0ULL ||
                        ((val & CR0_PG) && !(val & CR0_PE)) ||
                        ((val & CR0_NW) && !(val & CR0_CD))) {
                        inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                        return VMEXIT_RESUME;
                    }
                    uint64_t cr0_fixed0_urg = rdmsr(MSR_IA32_VMX_CR0_FIXED0) & ~(CR0_PE | CR0_PG);
                    uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
                    uint64_t new_cr0 = (val | cr0_fixed0_urg) & cr0_fixed1;
                    vmcs_write(VMCS_CR0_READ_SHADOW, val);
                    vmcs_write(VMCS_GUEST_CR0, new_cr0);

                    /* Intel SDM Vol 3C 26.3.1.5: keep EFER.LMA and IA32E_MODE synced with CR0.PG & EFER.LME. */
                    uint64_t guest_efer = vmcs_read(VMCS_GUEST_IA32_EFER);
                    uint64_t entry_ctl = vmcs_read(VMCS_VM_ENTRY_CONTROLS);
                    if ((new_cr0 & CR0_PG) && (guest_efer & (1ULL << 8))) {
                        guest_efer |= (1ULL << 10);
                        entry_ctl |= VM_ENTRY_IA32E_MODE;
                    } else {
                        guest_efer &= ~(1ULL << 10);
                        entry_ctl &= ~(uint64_t)VM_ENTRY_IA32E_MODE;
                    }
                    vmcs_write(VMCS_GUEST_IA32_EFER, guest_efer);
                    vmcs_write(VMCS_VM_ENTRY_CONTROLS, entry_ctl);
                    invvpid_vcpu(vcpu);

                    advance_guest_rip();
                    return VMEXIT_RESUME;
                }
                if (val & ~rdmsr(MSR_IA32_VMX_CR4_FIXED1)) {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                    return VMEXIT_RESUME;
                }
                if (!hv->nested_enabled && (val & CR4_VMXE)) {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                    return VMEXIT_RESUME;
                }
                bool lma = ((vmcs_read(VMCS_GUEST_IA32_EFER) & (1ULL << 10)) != 0ULL);
                uint64_t old_cr4 = vmcs_read(VMCS_CR4_READ_SHADOW);
                if (lma && !(val & CR4_PAE)) {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                    return VMEXIT_RESUME;
                }
                if (lma && ((val ^ old_cr4) & CR4_LA57)) {
                    inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                    return VMEXIT_RESUME;
                }
                if (!(old_cr4 & CR4_PCIDE) && (val & CR4_PCIDE)) {
                    if (!lma || (vmcs_read(VMCS_GUEST_CR3) & 0xFFFULL) != 0ULL) {
                        inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                        return VMEXIT_RESUME;
                    }
                }
                if (hv->nested_enabled) {
                    vcpu->nested.l1_cr4_vmxe = (val & CR4_VMXE) ? 1U : 0U;
                    vmcs_write(VMCS_CR4_READ_SHADOW, val);
                } else {
                    vmcs_write(VMCS_CR4_READ_SHADOW, val & ~CR4_VMXE);
                }
                vmcs_write(VMCS_GUEST_CR4, val | rdmsr(MSR_IA32_VMX_CR4_FIXED0));
                invvpid_vcpu(vcpu);
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            if (access_type == 1) {
                uint64_t val = 0;
                if (cr_num == 0) val = vmcs_read(VMCS_CR0_READ_SHADOW);
                else if (cr_num == 4) val = vmcs_read(VMCS_CR4_READ_SHADOW);
                else if (cr_num == 3) val = vmcs_read(VMCS_GUEST_CR3);
                if (reg_idx == 4) vmcs_write(VMCS_GUEST_RSP, val);
                else *gpr_ptrs[reg_idx] = val;
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            if (access_type == 2) {
                /* CLTS: clear CR0.TS in both shadow and guest CR0. */
                vmcs_write(VMCS_CR0_READ_SHADOW, vmcs_read(VMCS_CR0_READ_SHADOW) & ~CR0_TS);
                vmcs_write(VMCS_GUEST_CR0, vmcs_read(VMCS_GUEST_CR0) & ~CR0_TS);
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            if (access_type == 3) {
                /* LMSW: update CR0[3:0] without clearing CR0.PE. */
                uint64_t src = (qual >> 16) & 0xFFFFULL;
                uint64_t old_shadow = vmcs_read(VMCS_CR0_READ_SHADOW);
                uint64_t new_shadow = (old_shadow & ~0xFULL) | (src & 0xFULL) | (old_shadow & CR0_PE);
                uint64_t cr0_fixed0_urg = rdmsr(MSR_IA32_VMX_CR0_FIXED0) & ~(CR0_PE | CR0_PG);
                uint64_t cr0_fixed1 = rdmsr(MSR_IA32_VMX_CR0_FIXED1);
                vmcs_write(VMCS_CR0_READ_SHADOW, new_shadow);
                vmcs_write(VMCS_GUEST_CR0, (new_shadow | cr0_fixed0_urg) & cr0_fixed1);
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_XSETBV: {
            if (guest_cpl() != 0U) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            if (!(vmcs_read(VMCS_GUEST_CR4) & CR4_OSXSAVE)) {
                inject_hw_exception(INTR_INFO_VECTOR_UD, false, 0);
                return VMEXIT_RESUME;
            }
            uint32_t idx = (uint32_t)regs->rcx;
            uint64_t val = ((uint64_t)(uint32_t)regs->rdx << 32) | (uint32_t)regs->rax;
            uint32_t sup_lo = 0, sup_hi = 0;
            cpuid_ex(0x0D, 0, &sup_lo, NULL, NULL, &sup_hi);
            uint64_t supported_xcr0 = ((uint64_t)sup_hi << 32) | sup_lo;
            if (idx == 0 && (val & 1ULL) != 0 &&
                !((val & 4ULL) && !(val & 2ULL)) &&
                (val & ~supported_xcr0) == 0) {
                xsetbv(idx, val);
                advance_guest_rip();
            } else {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
            }
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_HLT: {
            for (uint32_t k = 0; k < 256U; k++) cpu_pause();
            if (vcpu->dbc_owner) {
                hv_wdt_check(vcpu);
                hv_poll_dbc_once(hv);
            }
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_MWAIT: {
            for (uint32_t k = 0; k < 128U; k++) cpu_pause();
            if (vcpu->dbc_owner) {
                hv_wdt_check(vcpu);
                hv_poll_dbc_once(hv);
            }
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_INVD: {
            if (guest_cpl() != 0U) {
                inject_hw_exception(INTR_INFO_VECTOR_GP, true, 0);
                return VMEXIT_RESUME;
            }
            wbinvd();
            advance_guest_rip();
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_INIT_SIGNAL: {
            vcpu->init_exits++;
            memset(regs, 0, sizeof(*regs));
            uint32_t sig = 0;
            cpuid_ex(1, 0, &sig, NULL, NULL, NULL);
            regs->rdx = (uint64_t)sig;
            reset_ap_state_on_init(vcpu);
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_SIPI_SIGNAL: {
            vcpu->sipi_exits++;
            if (hv->keep_ap_awake_pre_sipi && vcpu->cpu_id > 0) {
                uint32_t proc_ctl = (uint32_t)vmcs_read(VMCS_CPU_BASED_VM_EXEC_CONTROL);
                proc_ctl &= ~(CPU_BASED_MWAIT_EXITING | CPU_BASED_HLT_EXITING);
                vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, proc_ctl);
            }
            uint64_t vector = vmcs_read(VMCS_EXIT_QUALIFICATION) & 0xFFULL;
            vmcs_write(VMCS_GUEST_CS_SELECTOR, vector << 8);
            vmcs_write(VMCS_GUEST_CS_BASE, vector << 12);
            vmcs_write(VMCS_GUEST_CS_LIMIT, 0xFFFFU);
            vmcs_write(VMCS_GUEST_CS_AR_BYTES, 0x009BU);
            vmcs_write(VMCS_GUEST_RIP, 0);
            if (!hv->preempt_bsp_only || vcpu->cpu_id == 0) {
                vmcs_write(VMCS_GUEST_PREEMPTION_TIMER_VALUE, vcpu->preempt_reload);
            }
            vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);
            vcpu->wait_for_sipi = 0;
            return VMEXIT_RESUME;
        }

        case EXIT_REASON_EPT_MISCONFIG: {
            uint64_t gpa = vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS);
            uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
            if (gpa < 0x40000000000ULL) {
                uint64_t page = gpa & ~0xFFFULL;
                if (page == vcpu->last_misconfig_gpa) {
                    vcpu->misconfig_streak++;
                } else {
                    vcpu->last_misconfig_gpa = page;
                    vcpu->misconfig_streak = 1;
                }
                if (vcpu->misconfig_streak < 4U && hv_ept_repair_entry(hv, gpa, true) == 0) {
                    return VMEXIT_RESUME;
                }
            }
            record_fault_and_maybe_reset(vcpu, 0xECU, reason, vcpu->misconfig_streak, rip, gpa, false);
            for (;;) {
                if (vcpu->dbc_owner) hv_poll_dbc_once(hv);
                cpu_pause();
            }
        }

        case EXIT_REASON_EPT_VIOLATION: {
            uint64_t gpa = vmcs_read(VMCS_GUEST_PHYSICAL_ADDRESS);
            if (hv->txhc_hidden_in_ept && hv->txhc_bar0 != 0 &&
                gpa >= hv->txhc_bar0 && gpa < hv->txhc_bar0 + 0x10000ULL) {
                /* Silently absorb accesses to L0-owned TXHC MMIO. */
                advance_guest_rip();
                return VMEXIT_RESUME;
            }
            if (gpa < 0x40000000000ULL) {
                uint64_t page = gpa & ~0xFFFULL;
                if (page == vcpu->last_ept_vio_gpa) {
                    vcpu->ept_vio_streak++;
                } else {
                    vcpu->last_ept_vio_gpa = page;
                    vcpu->ept_vio_streak = 1;
                }
                if (vcpu->ept_vio_streak < 4U && hv_ept_repair_entry(hv, gpa, false) == 0) {
                    return VMEXIT_RESUME;
                }
            }
            uint64_t qual = vmcs_read(VMCS_EXIT_QUALIFICATION);
            uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
            record_fault_and_maybe_reset(vcpu, 0xEEU, reason, (uint32_t)qual, rip, gpa, false);
            for (;;) {
                if (vcpu->dbc_owner) hv_poll_dbc_once(hv);
                cpu_pause();
            }
        }

        case EXIT_REASON_TRIPLE_FAULT: {
            uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
            record_fault_and_maybe_reset(vcpu, 0xFFU, reason, 0, rip, 0, true);
            for (;;) {
                if (vcpu->dbc_owner) hv_poll_dbc_once(hv);
                cpu_pause();
            }
        }

        case EXIT_REASON_VMCLEAR:
        case EXIT_REASON_VMLAUNCH:
        case EXIT_REASON_VMPTRLD:
        case EXIT_REASON_VMPTRST:
        case EXIT_REASON_VMREAD:
        case EXIT_REASON_VMRESUME:
        case EXIT_REASON_VMWRITE:
        case EXIT_REASON_VMXOFF:
        case EXIT_REASON_VMXON:
        case EXIT_REASON_INVEPT:
        case EXIT_REASON_INVVPID:
        case EXIT_REASON_VMFUNC:
            return nested_handle_vmx_exit(vcpu, regs, reason);

        default: {
            uint64_t len = vmcs_read(VMCS_VM_EXIT_INSTRUCTION_LEN);
            if (len == 0) {
                uint64_t rip = vmcs_read(VMCS_GUEST_RIP);
                record_fault_and_maybe_reset(vcpu, 0xDDU, reason, 0, rip, 0, false);
                for (;;) {
                    if (vcpu->dbc_owner) hv_poll_dbc_once(hv);
                    cpu_pause();
                }
            }
            advance_guest_rip();
            return VMEXIT_RESUME;
        }
    }
}

int hv_vmexit_handler(HV_VCPU *vcpu, GUEST_REGS *regs) {
    uint32_t raw_reason = (uint32_t)vmcs_read(VMCS_VM_EXIT_REASON);
    uint32_t reason = raw_reason & 0xFFFFU;
    vcpu->total_exits++;
    snapshot_vcpu(vcpu, raw_reason);

    if (vcpu->nested.in_l2) {
        int rc = nested_handle_l2_exit(vcpu, regs, reason);
        if (rc == VMEXIT_RESUME) {
            if (!vcpu->nested.in_l2) {
                hv_maybe_inject_pending_nmi(vcpu);
            }
            hv_maybe_sync_local_ept(vcpu);
        }
        return rc;
    }

    int rc = hv_vmexit_dispatch(vcpu, regs, reason);
    if (rc == VMEXIT_RESUME && !vcpu->nested.in_l2) {
        hv_maybe_inject_pending_nmi(vcpu);
    }
    if (rc == VMEXIT_RESUME) {
        hv_maybe_sync_local_ept(vcpu);
    }
    return rc;
}
