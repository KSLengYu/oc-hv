/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vmx.h"
#include "hv.h"

int asm_invept(uint64_t type, INVEPT_DESC *desc) {
    (void)type;
    (void)desc;
    return 0;
}

static void init_wb_mtrr(HV_MTRR_STATE *m) {
    memset(m, 0, sizeof(*m));
    m->enabled = 1;
    m->fixed_enabled = 1;
    m->default_type = EPT_MT_WB;
    m->phys_mask = ((1ULL << 42) - 1ULL) & ~0xFFFULL;
    m->var_count = 16;
}

int main(void) {
    const uint64_t sz_4k = 0x1000ULL;
    const uint64_t sz_2m = 0x200000ULL;
    const uint64_t sz_1g = 0x40000000ULL;

    /* 1. Contained 64MB UC variable MTRR strictly inside 1GB page [0x40000000, 0x80000000). */
    {
        HV_MTRR_STATE m;
        init_wb_mtrr(&m);
        m.var[0].valid = 1;
        m.var[0].base = 0x50000000ULL;
        m.var[0].mask = (~(0x04000000ULL - 1ULL)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_UC;

        assert(hv_mtrr_range_needs_split(&m, 0x40000000ULL, sz_1g) == true);
        assert(hv_mtrr_type_for_range(&m, 0x40000000ULL, sz_1g) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x4FE00000ULL, sz_2m) == EPT_MT_WB);
        assert(hv_mtrr_type_for_range(&m, 0x50000000ULL, sz_2m) == EPT_MT_UC);
        assert(hv_mtrr_range_needs_split(&m, 0x50000000ULL, sz_2m) == false);
        assert(hv_mtrr_type_for_range(&m, 0x54000000ULL, sz_2m) == EPT_MT_WB);
        printf("[PASS] test 1: contained UC variable MTRR inside 1GB page\n");
    }

    /* 2. Non-contiguous variable MTRR mask (hole in bit 21; matches 2MB slices where bit 22 == 0). */
    {
        HV_MTRR_STATE m;
        init_wb_mtrr(&m);
        m.var[0].valid = 1;
        m.var[0].base = 0x100000000ULL;
        /* Require upper bits + bit 22 == 0, ignore bit 21 (non-contiguous mask). */
        m.var[0].mask = ((~(0x04000000ULL - 1ULL)) | (1ULL << 22)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_WC;

        assert(hv_mtrr_range_needs_split(&m, 0x100000000ULL, sz_1g) == true);
        /* 0x100000000 has bit22=0 -> WC; 0x100200000 has bit22=0 -> WC; 0x100400000 has bit22=1 -> WB. */
        assert(hv_mtrr_type_for_range(&m, 0x100000000ULL, sz_2m) == EPT_MT_WC);
        assert(hv_mtrr_type_for_range(&m, 0x100200000ULL, sz_2m) == EPT_MT_WC);
        assert(hv_mtrr_type_for_range(&m, 0x100400000ULL, sz_2m) == EPT_MT_WB);
        assert(hv_mtrr_range_needs_split(&m, 0x100000000ULL, sz_2m) == false);
        /* Partial 1GB with WC + default WB conflicts -> conservative UC if left unsplit. */
        assert(hv_mtrr_type_for_range(&m, 0x100000000ULL, sz_1g) == EPT_MT_UC);
        printf("[PASS] test 2: non-contiguous variable MTRR mask\n");
    }

    /* 3. RTX 5070 8GB BAR1 at 0x3fc00000000 (default UC vs WB+UC variable MTRR). */
    {
        HV_MTRR_STATE m;
        init_wb_mtrr(&m);
        m.default_type = EPT_MT_UC;
        /* RAM 0..32GB is WB. */
        m.var[0].valid = 1;
        m.var[0].base = 0x0ULL;
        m.var[0].mask = (~(0x800000000ULL - 1ULL)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_WB;
        assert(hv_mtrr_type_for_range(&m, 0x3fc00000000ULL, sz_1g) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x3fd00000000ULL, sz_1g) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x100000000ULL, sz_1g) == EPT_MT_WB);

        /* Default WB with explicit 8GB UC BAR1 MTRR at 0x3fc00000000. */
        m.default_type = EPT_MT_WB;
        m.var[0].valid = 1;
        m.var[0].base = 0x3fc00000000ULL;
        m.var[0].mask = (~(0x200000000ULL - 1ULL)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_UC;
        assert(hv_mtrr_type_for_range(&m, 0x3fc00000000ULL, sz_1g) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x3fdfe000000ULL, sz_2m) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x3fe00000000ULL, sz_1g) == EPT_MT_WB);
        /* Partial WB MTRR over default UC must NOT upgrade page to WB. */
        m.default_type = EPT_MT_UC;
        m.var[0].base = 0x3fc00000000ULL;
        m.var[0].mask = (~(0x00200000ULL - 1ULL)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_WB;
        assert(hv_mtrr_range_needs_split(&m, 0x3fc00000000ULL, sz_1g) == true);
        assert(hv_mtrr_type_for_range(&m, 0x3fc00000000ULL, sz_1g) == EPT_MT_UC);
        printf("[PASS] test 3: RTX 5070 8GB BAR1 at 0x3fc00000000\n");
    }

    /* 4. Fixed MTRRs in 0..1MB (0x00000 WB RAM vs 0xA0000 UC VGA). */
    {
        HV_MTRR_STATE m;
        init_wb_mtrr(&m);
        m.fix64k = 0x0606060606060606ULL; /* WB */
        m.fix16k[0] = 0x0606060606060606ULL; /* WB */
        m.fix16k[1] = 0x0000000000000000ULL; /* UC VGA A0000..BFFFF */
        for (int i = 0; i < 8; i++) m.fix4k[i] = 0x0000000000000000ULL;

        assert(hv_mtrr_range_needs_split(&m, 0x0ULL, sz_2m) == true);
        assert(hv_mtrr_type_for_range(&m, 0x0ULL, sz_2m) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0x0ULL, sz_4k) == EPT_MT_WB);
        assert(hv_mtrr_type_for_range(&m, 0xA0000ULL, sz_4k) == EPT_MT_UC);
        assert(hv_mtrr_type_for_range(&m, 0xC0000ULL, sz_4k) == EPT_MT_UC);
        printf("[PASS] test 4: fixed MTRRs 0..1MB split & 4KB types\n");
    }

    /* 5. Intel SDM overlap precedence (UC beats all; WT beats WB; WC+WB -> UC). */
    {
        HV_MTRR_STATE m;
        init_wb_mtrr(&m);
        /* Two overlapping 2MB MTRRs: WB + WT -> WT */
        m.var[0].valid = 1;
        m.var[0].base = 0x200000000ULL;
        m.var[0].mask = (~(sz_2m - 1ULL)) & m.phys_mask;
        m.var[0].memtype = EPT_MT_WB;
        m.var[1].valid = 1;
        m.var[1].base = 0x200000000ULL;
        m.var[1].mask = (~(sz_2m - 1ULL)) & m.phys_mask;
        m.var[1].memtype = EPT_MT_WT;
        assert(hv_mtrr_type_for_range(&m, 0x200000000ULL, sz_2m) == EPT_MT_WT);

        /* Add UC -> UC */
        m.var[2].valid = 1;
        m.var[2].base = 0x200000000ULL;
        m.var[2].mask = (~(sz_2m - 1ULL)) & m.phys_mask;
        m.var[2].memtype = EPT_MT_UC;
        assert(hv_mtrr_type_for_range(&m, 0x200000000ULL, sz_2m) == EPT_MT_UC);

        /* WC + WB -> UC */
        m.var[2].valid = 0;
        m.var[1].memtype = EPT_MT_WC;
        assert(hv_mtrr_type_for_range(&m, 0x200000000ULL, sz_2m) == EPT_MT_UC);
        printf("[PASS] test 5: Intel SDM overlap precedence\n");
    }

    printf("ALL MTRR/EPT UNIT TESTS PASSED\n");
    return 0;
}
