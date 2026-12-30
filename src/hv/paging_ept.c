/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch_x86.h"
#include "vmx.h"
#include "hv.h"

extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);

#define PAGE_SIZE_4K        0x1000ULL
#define PAGE_SIZE_2M        0x200000ULL
#define PAGE_SIZE_1G        0x40000000ULL
#define ADDR_MASK_4K        0x000FFFFFFFFFF000ULL
#define ADDR_MASK_2M        0x000FFFFFFFE00000ULL
#define ADDR_MASK_1G        0x000FFFFFC0000000ULL
#define HV_IDMAP_PML4_COUNT 8ULL   /* 4TB identity map */
#define HV_IDMAP_LIMIT      (HV_IDMAP_PML4_COUNT << 39)

/* x86_64 paging bits */
#define PTE_P               (1ULL << 0)
#define PTE_RW              (1ULL << 1)
#define PTE_PWT             (1ULL << 3)
#define PTE_PCD             (1ULL << 4)
#define PTE_PS              (1ULL << 7)

static inline void ept_lock_acquire(HV_GLOBAL *hv) {
    while (__sync_lock_test_and_set(&hv->ept_lock, 1U)) {
        cpu_pause();
    }
}

static inline void ept_lock_release(HV_GLOBAL *hv) {
    __sync_lock_release(&hv->ept_lock);
}

uint64_t hv_query_phys_addr_mask(void) {
    uint32_t ext_max = 0;
    cpuid_ex(0x80000000U, 0, &ext_max, NULL, NULL, NULL);
    uint32_t pbits = 36U;
    if (ext_max >= 0x80000008U) {
        uint32_t eax = 0;
        cpuid_ex(0x80000008U, 0, &eax, NULL, NULL, NULL);
        uint32_t raw = eax & 0xFFU;
        if (raw >= 32U && raw <= 52U) {
            pbits = raw;
        }
    }
    uint64_t full = (pbits >= 52U) ? 0x000FFFFFFFFFFFFFULL : ((1ULL << pbits) - 1ULL);
    return full & ADDR_MASK_4K;
}

void *hv_alloc_pages(HV_GLOBAL *hv, uint32_t count, uint64_t *pa_out) {
    if (!hv || count == 0) {
        return NULL;
    }
    if (hv->pool_used_pages + count > hv->pool_total_pages) {
        return NULL;
    }
    uint64_t off = (uint64_t)hv->pool_used_pages * PAGE_SIZE_4K;
    hv->pool_used_pages += count;
    void *va = hv->pool_va + off;
    if (pa_out) {
        *pa_out = hv->pool_pa + off;
    }
    memset(va, 0, (size_t)count * (size_t)PAGE_SIZE_4K);
    return va;
}

void hv_read_mtrrs(HV_MTRR_STATE *mtrr) {
    memset(mtrr, 0, sizeof(*mtrr));
    uint64_t phys_mask = hv_query_phys_addr_mask();
    mtrr->phys_mask = phys_mask;

    uint64_t cap = rdmsr(MSR_IA32_MTRRCAP);
    uint64_t def = rdmsr(MSR_IA32_MTRR_DEF_TYPE);

    mtrr->default_type = (uint8_t)(def & 0xFFU);
    mtrr->enabled = (uint8_t)((def >> 11) & 1U);
    mtrr->fixed_enabled = (uint8_t)((def >> 10) & 1U);

    if (mtrr->enabled && mtrr->fixed_enabled && ((cap >> 8) & 1U)) {
        mtrr->fix64k = rdmsr(MSR_IA32_MTRR_FIX64K_00000);
        mtrr->fix16k[0] = rdmsr(MSR_IA32_MTRR_FIX16K_80000);
        mtrr->fix16k[1] = rdmsr(MSR_IA32_MTRR_FIX16K_A0000);
        for (int i = 0; i < 8; i++) {
            mtrr->fix4k[i] = rdmsr(MSR_IA32_MTRR_FIX4K_C0000 + (uint32_t)i);
        }
    }

    uint8_t vcnt = (uint8_t)(cap & 0xFFU);
    if (vcnt > HV_MAX_VAR_MTRRS) {
        vcnt = HV_MAX_VAR_MTRRS;
    }
    mtrr->var_count = vcnt;
    for (uint8_t i = 0; i < vcnt; i++) {
        uint64_t base_msr = rdmsr(MSR_IA32_MTRR_PHYSBASE0 + (uint32_t)i * 2U);
        uint64_t mask_msr = rdmsr(MSR_IA32_MTRR_PHYSMASK0 + (uint32_t)i * 2U);
        if (mask_msr & (1ULL << 11)) {
            mtrr->var[i].valid = 1;
            mtrr->var[i].base = base_msr & phys_mask;
            mtrr->var[i].mask = mask_msr & phys_mask;
            mtrr->var[i].memtype = (uint8_t)(base_msr & 0xFFU);
        }
    }
}

static uint8_t sanitize_mtrr_type(uint8_t t) {
    if (t == EPT_MT_UC || t == EPT_MT_WC || t == EPT_MT_WT || t == EPT_MT_WP || t == EPT_MT_WB) {
        return t;
    }
    return EPT_MT_UC;
}

static uint8_t merge_mtrr_types(uint8_t a, uint8_t b) {
    if (a == b) {
        return a;
    }
    /* Intel SDM overlap rule: UC wins over all; WT beats WB; other conflicts fall back to UC. */
    if (a == EPT_MT_UC || b == EPT_MT_UC) {
        return EPT_MT_UC;
    }
    if ((a == EPT_MT_WT && b == EPT_MT_WB) || (a == EPT_MT_WB && b == EPT_MT_WT)) {
        return EPT_MT_WT;
    }
    return EPT_MT_UC;
}

static bool var_mtrr_overlaps_page(const HV_VAR_MTRR *v, uint64_t base, uint64_t size) {
    uint64_t page_mask = ~(size - 1ULL);
    return (((base ^ v->base) & v->mask & page_mask) == 0ULL);
}

static bool var_mtrr_partial_on_page(const HV_VAR_MTRR *v, uint64_t base, uint64_t size) {
    return var_mtrr_overlaps_page(v, base, size) && ((v->mask & (size - 1ULL)) != 0ULL);
}

bool hv_mtrr_range_needs_split(const HV_MTRR_STATE *mtrr, uint64_t base, uint64_t size) {
    if (!mtrr || !mtrr->enabled || size <= PAGE_SIZE_4K) {
        return false;
    }
    if (mtrr->fixed_enabled && base < 0x100000ULL) {
        return true;
    }
    for (uint8_t i = 0; i < mtrr->var_count; i++) {
        if (!mtrr->var[i].valid) continue;
        if (var_mtrr_partial_on_page(&mtrr->var[i], base, size)) {
            return true;
        }
    }
    return false;
}

uint8_t hv_mtrr_type_for_range(const HV_MTRR_STATE *mtrr, uint64_t base, uint64_t size) {
    if (!mtrr || !mtrr->enabled) {
        return EPT_MT_WB;
    }

    /* Fixed MTRRs cover 0..0x100000 (first 1MB). Keep conservative UC if larger than 4KB. */
    if (mtrr->fixed_enabled && base < 0x100000ULL) {
        if (size > PAGE_SIZE_4K) {
            return EPT_MT_UC;
        }
        if (base < 0x80000ULL) {
            uint64_t idx = base >> 16;
            return sanitize_mtrr_type((uint8_t)((mtrr->fix64k >> (idx * 8U)) & 0xFFU));
        } else if (base < 0xC0000ULL) {
            uint64_t reg = (base - 0x80000ULL) >> 17;
            uint64_t idx = ((base - 0x80000ULL) >> 14) & 7ULL;
            return sanitize_mtrr_type((uint8_t)((mtrr->fix16k[reg] >> (idx * 8U)) & 0xFFU));
        } else {
            uint64_t reg = (base - 0xC0000ULL) >> 15;
            uint64_t idx = ((base - 0xC0000ULL) >> 12) & 7ULL;
            return sanitize_mtrr_type((uint8_t)((mtrr->fix4k[reg] >> (idx * 8U)) & 0xFFU));
        }
    }

    bool matched = false;
    bool any_partial = false;
    uint8_t def_mt = sanitize_mtrr_type(mtrr->default_type);
    uint8_t result = def_mt;

    for (uint8_t i = 0; i < mtrr->var_count; i++) {
        if (!mtrr->var[i].valid) continue;
        if (!var_mtrr_overlaps_page(&mtrr->var[i], base, size)) {
            continue;
        }
        if (size > PAGE_SIZE_4K && var_mtrr_partial_on_page(&mtrr->var[i], base, size)) {
            any_partial = true;
        }
        uint8_t mt = sanitize_mtrr_type(mtrr->var[i].memtype);
        if (!matched) {
            result = mt;
            matched = true;
        } else {
            result = merge_mtrr_types(result, mt);
        }
    }

    /* For an unsplit page only partially covered by variable MTRR(s), merge with default_type
       so a partial WB MTRR never upgrades UC default regions to WB. */
    if (matched && any_partial) {
        result = merge_mtrr_types(result, def_mt);
    }

    return result;
}

static uint64_t *split_host_1g_to_2m(HV_GLOBAL *hv, uint64_t *pdpt_entry) {
    if (!(*pdpt_entry & PTE_PS)) {
        return (uint64_t *)(uintptr_t)(*pdpt_entry & ADDR_MASK_4K);
    }
    uint64_t pa = 0;
    uint64_t *pd = (uint64_t *)hv_alloc_pages(hv, 1, &pa);
    if (!pd) return NULL;
    uint64_t base = *pdpt_entry & ADDR_MASK_1G;
    uint64_t flags = *pdpt_entry & (PTE_P | PTE_RW | PTE_PWT | PTE_PCD);
    for (uint64_t i = 0; i < 512ULL; i++) {
        pd[i] = (base + i * PAGE_SIZE_2M) | flags | PTE_PS;
    }
    *pdpt_entry = pa | PTE_P | PTE_RW;
    return pd;
}

static uint64_t *split_host_2m_to_4k(HV_GLOBAL *hv, uint64_t *pd_entry) {
    if (!(*pd_entry & PTE_PS)) {
        return (uint64_t *)(uintptr_t)(*pd_entry & ADDR_MASK_4K);
    }
    uint64_t pa = 0;
    uint64_t *pt = (uint64_t *)hv_alloc_pages(hv, 1, &pa);
    if (!pt) return NULL;
    uint64_t base = *pd_entry & ADDR_MASK_2M;
    uint64_t flags = *pd_entry & (PTE_P | PTE_RW | PTE_PWT | PTE_PCD);
    for (uint64_t i = 0; i < 512ULL; i++) {
        pt[i] = (base + i * PAGE_SIZE_4K) | flags;
    }
    *pd_entry = pa | PTE_P | PTE_RW;
    return pt;
}

static int mark_host_cr3_uc_range(HV_GLOBAL *hv, uint64_t *pml4, uint64_t base, uint64_t size) {
    if (base == 0 || size == 0 || base >= HV_IDMAP_LIMIT) {
        return 0;
    }
    uint64_t start = base & ~(PAGE_SIZE_4K - 1ULL);
    uint64_t end = (base + size + PAGE_SIZE_4K - 1ULL) & ~(PAGE_SIZE_4K - 1ULL);
    if (end < start || end > HV_IDMAP_LIMIT) {
        end = HV_IDMAP_LIMIT;
    }
    for (uint64_t addr = start; addr < end; addr += PAGE_SIZE_4K) {
        uint64_t pml4_i = (addr >> 39) & 0x1FFULL;
        if (pml4_i >= HV_IDMAP_PML4_COUNT) continue;
        uint64_t pdpt_i = (addr >> 30) & 0x1FFULL;
        uint64_t pd_i = (addr >> 21) & 0x1FFULL;
        uint64_t pt_i = (addr >> 12) & 0x1FFULL;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4[pml4_i] & ADDR_MASK_4K);
        uint64_t *pd = split_host_1g_to_2m(hv, &pdpt[pdpt_i]);
        if (!pd) return -1;
        uint64_t *pt = split_host_2m_to_4k(hv, &pd[pd_i]);
        if (!pt) return -1;
        pt[pt_i] = addr | PTE_P | PTE_RW | PTE_PCD | PTE_PWT;
    }
    return 0;
}

int hv_build_host_cr3(HV_GLOBAL *hv) {
    uint64_t pml4_pa = 0;
    uint64_t *pml4 = (uint64_t *)hv_alloc_pages(hv, 1, &pml4_pa);
    if (!pml4) return -1;

    /* Identity map 0 .. 4TB (8 PML4 entries x 512 1GB pages). */
    for (uint64_t pml4_i = 0; pml4_i < HV_IDMAP_PML4_COUNT; pml4_i++) {
        uint64_t pdpt_pa = 0;
        uint64_t *pdpt = (uint64_t *)hv_alloc_pages(hv, 1, &pdpt_pa);
        if (!pdpt) return -1;
        pml4[pml4_i] = pdpt_pa | PTE_P | PTE_RW;
        for (uint64_t j = 0; j < 512ULL; j++) {
            uint64_t addr = ((pml4_i << 9) | j) * PAGE_SIZE_1G;
            pdpt[j] = addr | PTE_P | PTE_RW | PTE_PS;
        }
    }

    /* Mark TXHC BAR0 (64KB) as Uncacheable (PCD=1 | PWT=1) in Host CR3. */
    if (hv->txhc_bar0 != 0) {
        if (mark_host_cr3_uc_range(hv, pml4, hv->txhc_bar0, 0x10000ULL) != 0) {
            return -1;
        }
    }

    /* Mark GOP framebuffer top 20-row diag banner region as UC in Host CR3. */
    if (hv->fb_pa != 0 && hv->fb_stride > 0U && hv->fb_stride <= 8192U) {
        uint64_t fb_bytes = (uint64_t)hv->fb_stride * 20ULL * 4ULL;
        if (mark_host_cr3_uc_range(hv, pml4, hv->fb_pa, fb_bytes) != 0) {
            return -1;
        }
    }

    hv->host_pml4_va = pml4;
    hv->host_cr3_pa = pml4_pa;
    return 0;
}

static uint64_t *split_ept_1g_to_2m(HV_GLOBAL *hv, uint64_t *pdpt_entry) {
    if (!(*pdpt_entry & EPT_LARGE_PAGE)) {
        return (uint64_t *)(uintptr_t)(*pdpt_entry & ADDR_MASK_4K);
    }
    uint64_t pa = 0;
    uint64_t *pd = (uint64_t *)hv_alloc_pages(hv, 1, &pa);
    if (!pd) return NULL;
    uint64_t base = *pdpt_entry & ADDR_MASK_1G;
    uint64_t perm = *pdpt_entry & EPT_RWX;
    for (uint64_t i = 0; i < 512ULL; i++) {
        uint64_t addr = base + i * PAGE_SIZE_2M;
        uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr, PAGE_SIZE_2M);
        pd[i] = addr | perm | ((uint64_t)mt << 3) | EPT_LARGE_PAGE;
    }
    *pdpt_entry = pa | EPT_RWX;
    return pd;
}

static uint64_t *split_ept_2m_to_4k(HV_GLOBAL *hv, uint64_t *pd_entry) {
    if (!(*pd_entry & EPT_LARGE_PAGE)) {
        return (uint64_t *)(uintptr_t)(*pd_entry & ADDR_MASK_4K);
    }
    uint64_t pa = 0;
    uint64_t *pt = (uint64_t *)hv_alloc_pages(hv, 1, &pa);
    if (!pt) return NULL;
    uint64_t base = *pd_entry & ADDR_MASK_2M;
    uint64_t perm = *pd_entry & EPT_RWX;
    for (uint64_t i = 0; i < 512ULL; i++) {
        uint64_t addr = base + i * PAGE_SIZE_4K;
        uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr, PAGE_SIZE_4K);
        pt[i] = addr | perm | ((uint64_t)mt << 3);
    }
    *pd_entry = pa | EPT_RWX;
    return pt;
}

int hv_build_ept01(HV_GLOBAL *hv) {
    hv_read_mtrrs(&hv->mtrr);

    uint64_t pml4_pa = 0;
    uint64_t *pml4 = (uint64_t *)hv_alloc_pages(hv, 1, &pml4_pa);
    if (!pml4) return -1;

    /* Identity map 0 .. 4TB (8 PML4 entries x 512 PDPT entries). */
    for (uint64_t pml4_i = 0; pml4_i < HV_IDMAP_PML4_COUNT; pml4_i++) {
        uint64_t pdpt_pa = 0;
        uint64_t *pdpt = (uint64_t *)hv_alloc_pages(hv, 1, &pdpt_pa);
        if (!pdpt) return -1;
        pml4[pml4_i] = pdpt_pa | EPT_RWX;

        for (uint64_t j = 0; j < 512ULL; j++) {
            uint64_t addr = ((pml4_i << 9) | j) * PAGE_SIZE_1G;
            uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr, PAGE_SIZE_1G);
            pdpt[j] = addr | EPT_RWX | ((uint64_t)mt << 3) | EPT_LARGE_PAGE;

            /* Always split 0..4GB into 2MB pages, plus any 1GB partially covered by MTRRs. */
            if (addr < 0x100000000ULL || hv_mtrr_range_needs_split(&hv->mtrr, addr, PAGE_SIZE_1G)) {
                uint64_t *pd = split_ept_1g_to_2m(hv, &pdpt[j]);
                if (!pd) {
                    return -1;
                }
                for (uint64_t k = 0; k < 512ULL; k++) {
                    uint64_t addr2m = addr + k * PAGE_SIZE_2M;
                    if (hv_mtrr_range_needs_split(&hv->mtrr, addr2m, PAGE_SIZE_2M)) {
                        if (!split_ept_2m_to_4k(hv, &pd[k])) {
                            return -1;
                        }
                    }
                }
            }
        }
    }

    hv->ept_pml4_va = pml4;
    hv->ept_pml4_pa = pml4_pa;
    /* Memory type WB (6) | Page-walk length 4 (3 << 3) | Paging root PA */
    hv->eptp = (pml4_pa & ADDR_MASK_4K) | (3ULL << 3) | 6ULL;
    return 0;
}

void hv_sync_ept01_mtrrs(HV_GLOBAL *hv) {
    if (!hv || !hv->ept_pml4_va) {
        return;
    }
    HV_MTRR_STATE fresh;
    hv_read_mtrrs(&fresh);

    ept_lock_acquire(hv);
    bool changed = (memcmp(&fresh, &hv->mtrr, sizeof(fresh)) != 0);
    if (changed) {
        hv->mtrr = fresh;
        for (uint64_t pml4_i = 0; pml4_i < HV_IDMAP_PML4_COUNT; pml4_i++) {
            uint64_t pml4e = hv->ept_pml4_va[pml4_i];
            if (!(pml4e & EPT_RWX)) continue;
            uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & ADDR_MASK_4K);
            for (uint64_t j = 0; j < 512ULL; j++) {
                uint64_t addr1g = ((pml4_i << 9) | j) * PAGE_SIZE_1G;
                uint64_t e1g = pdpt[j];
                if (e1g & EPT_LARGE_PAGE) {
                    if (hv_mtrr_range_needs_split(&hv->mtrr, addr1g, PAGE_SIZE_1G)) {
                        uint64_t *pd = split_ept_1g_to_2m(hv, &pdpt[j]);
                        if (pd) {
                            for (uint64_t k = 0; k < 512ULL; k++) {
                                uint64_t addr2m = addr1g + k * PAGE_SIZE_2M;
                                if (hv_mtrr_range_needs_split(&hv->mtrr, addr2m, PAGE_SIZE_2M)) {
                                    (void)split_ept_2m_to_4k(hv, &pd[k]);
                                }
                            }
                            continue;
                        }
                    }
                    uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr1g, PAGE_SIZE_1G);
                    pdpt[j] = (e1g & ~(7ULL << 3)) | ((uint64_t)mt << 3);
                } else if (e1g & EPT_RWX) {
                    uint64_t *pd = (uint64_t *)(uintptr_t)(e1g & ADDR_MASK_4K);
                    for (uint64_t k = 0; k < 512ULL; k++) {
                        uint64_t addr2m = addr1g + k * PAGE_SIZE_2M;
                        uint64_t e2m = pd[k];
                        if (e2m & EPT_LARGE_PAGE) {
                            if (hv_mtrr_range_needs_split(&hv->mtrr, addr2m, PAGE_SIZE_2M)) {
                                if (split_ept_2m_to_4k(hv, &pd[k])) {
                                    continue;
                                }
                            }
                            uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr2m, PAGE_SIZE_2M);
                            pd[k] = (e2m & ~(7ULL << 3)) | ((uint64_t)mt << 3);
                        } else if (e2m & EPT_RWX) {
                            uint64_t *pt = (uint64_t *)(uintptr_t)(e2m & ADDR_MASK_4K);
                            for (uint64_t m = 0; m < 512ULL; m++) {
                                uint64_t addr4k = addr2m + m * PAGE_SIZE_4K;
                                uint8_t mt = hv_mtrr_type_for_range(&hv->mtrr, addr4k, PAGE_SIZE_4K);
                                pt[m] = (pt[m] & ~(7ULL << 3)) | ((uint64_t)mt << 3);
                            }
                        }
                    }
                }
            }
        }
        (void)__sync_add_and_fetch(&hv->ept_gen, 1ULL);
    }
    ept_lock_release(hv);

    if (changed) {
        INVEPT_DESC ed = { hv->eptp, 0 };
        asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
    }
}

int hv_ept_repair_entry(HV_GLOBAL *hv, uint64_t gpa, bool force_uc) {
    if (!hv || !hv->ept_pml4_va || gpa >= HV_IDMAP_LIMIT) {
        return -1;
    }

    uint64_t pml4_i = (gpa >> 39) & 0x1FFULL;
    uint64_t pdpt_i = (gpa >> 30) & 0x1FFULL;
    uint64_t pd_i = (gpa >> 21) & 0x1FFULL;
    uint64_t pt_i = (gpa >> 12) & 0x1FFULL;
    bool hidden_txhc = (hv->txhc_hidden_in_ept && hv->txhc_bar0 != 0 &&
                        gpa >= hv->txhc_bar0 && gpa < hv->txhc_bar0 + 0x10000ULL);
    uint64_t leaf_perm = hidden_txhc ? 0ULL : EPT_RWX;

    ept_lock_acquire(hv);

    uint64_t pml4e = hv->ept_pml4_va[pml4_i];
    uint64_t pdpt_pa = pml4e & ADDR_MASK_4K;
    if (pdpt_pa == 0) {
        ept_lock_release(hv);
        return -1;
    }
    hv->ept_pml4_va[pml4_i] = pdpt_pa | EPT_RWX;

    uint64_t *pdpt = (uint64_t *)(uintptr_t)pdpt_pa;
    uint64_t pdpte = pdpt[pdpt_i];
    if (pdpte & EPT_LARGE_PAGE) {
        uint64_t addr1g = gpa & ADDR_MASK_1G;
        uint8_t mt = force_uc ? EPT_MT_UC : hv_mtrr_type_for_range(&hv->mtrr, addr1g, PAGE_SIZE_1G);
        pdpt[pdpt_i] = addr1g | leaf_perm | ((uint64_t)mt << 3) | EPT_LARGE_PAGE;
    } else {
        uint64_t pd_pa = pdpte & ADDR_MASK_4K;
        if (pd_pa == 0) {
            ept_lock_release(hv);
            return -1;
        }
        pdpt[pdpt_i] = pd_pa | EPT_RWX;

        uint64_t *pd = (uint64_t *)(uintptr_t)pd_pa;
        uint64_t pde = pd[pd_i];
        if (pde & EPT_LARGE_PAGE) {
            uint64_t addr2m = gpa & ADDR_MASK_2M;
            uint8_t mt = force_uc ? EPT_MT_UC : hv_mtrr_type_for_range(&hv->mtrr, addr2m, PAGE_SIZE_2M);
            pd[pd_i] = addr2m | leaf_perm | ((uint64_t)mt << 3) | EPT_LARGE_PAGE;
        } else {
            uint64_t pt_pa = pde & ADDR_MASK_4K;
            if (pt_pa == 0) {
                ept_lock_release(hv);
                return -1;
            }
            pd[pd_i] = pt_pa | EPT_RWX;

            uint64_t *pt = (uint64_t *)(uintptr_t)pt_pa;
            uint64_t addr4k = gpa & ADDR_MASK_4K;
            uint8_t mt = force_uc ? EPT_MT_UC : hv_mtrr_type_for_range(&hv->mtrr, addr4k, PAGE_SIZE_4K);
            pt[pt_i] = addr4k | leaf_perm | ((uint64_t)mt << 3);
        }
    }

    (void)__sync_add_and_fetch(&hv->ept_gen, 1ULL);
    ept_lock_release(hv);

    INVEPT_DESC ed = { hv->eptp, 0 };
    asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
    return 0;
}

int hv_ept_set_range(HV_GLOBAL *hv, uint64_t pa, uint64_t size, uint64_t rwx_mask) {
    if (!hv || !hv->ept_pml4_va || size == 0) {
        return -1;
    }
    if (pa > UINT64_MAX - size || pa + size > UINT64_MAX - (PAGE_SIZE_4K - 1ULL)) {
        return -1;
    }
    uint64_t start = pa & ~(PAGE_SIZE_4K - 1ULL);
    uint64_t end = (pa + size + PAGE_SIZE_4K - 1ULL) & ~(PAGE_SIZE_4K - 1ULL);
    if (end <= start) {
        return -1;
    }
    uint64_t perm = rwx_mask & EPT_RWX;
    int rc = 0;

    ept_lock_acquire(hv);
    for (uint64_t addr = start; addr < end; addr += PAGE_SIZE_4K) {
        uint64_t pml4_i = (addr >> 39) & 0x1FFULL;
        if (pml4_i >= HV_IDMAP_PML4_COUNT) {
            continue;
        }
        uint64_t pdpt_i = (addr >> 30) & 0x1FFULL;
        uint64_t pd_i = (addr >> 21) & 0x1FFULL;
        uint64_t pt_i = (addr >> 12) & 0x1FFULL;

        uint64_t pdpt_pa = hv->ept_pml4_va[pml4_i] & ADDR_MASK_4K;
        if (pdpt_pa == 0) {
            rc = -1;
            break;
        }
        uint64_t *pdpt = (uint64_t *)(uintptr_t)pdpt_pa;
        uint64_t *pd = split_ept_1g_to_2m(hv, &pdpt[pdpt_i]);
        if (!pd) {
            rc = -1;
            break;
        }
        uint64_t *pt = split_ept_2m_to_4k(hv, &pd[pd_i]);
        if (!pt) {
            rc = -1;
            break;
        }

        uint64_t entry = pt[pt_i] & ~EPT_RWX;
        pt[pt_i] = entry | perm;
    }
    if (rc == 0) {
        (void)__sync_add_and_fetch(&hv->ept_gen, 1ULL);
    }
    ept_lock_release(hv);
    if (rc == 0) {
        INVEPT_DESC ed = { hv->eptp, 0 };
        asm_invept(INVEPT_TYPE_SINGLE_CONTEXT, &ed);
    }
    return rc;
}
