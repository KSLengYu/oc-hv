/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "uefi.h"
#include "arch_x86.h"
#include "console.h"
#include "xhci_dbc.h"
#include "protocol.h"
#include "hv.h"

extern void *memset(void *dst, int c, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);

static EFI_GUID g_mp_guid = EFI_MP_SERVICES_PROTOCOL_GUID;
static EFI_GUID g_pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
static EFI_GUID g_acpi20_guid = EFI_ACPI_20_TABLE_GUID;

static EFI_SYSTEM_TABLE *g_st = NULL;
static EFI_BOOT_SERVICES *g_bs = NULL;
static EFI_MP_SERVICES_PROTOCOL *g_mp = NULL;
static EFI_PCI_IO_PROTOCOL *g_txhc_pci = NULL;

static HV_GLOBAL *g_hv = NULL;
static uint64_t g_hv_pa = 0;
static UINTN g_hv_pages = 0;
static uint64_t g_pool_pa = 0;
static UINTN g_pool_pages = HV_PAGE_POOL_PAGES;
static uint64_t g_dbc_dma_pa = 0;
static UINTN g_dbc_dma_pages = DBC_DMA_MIN_BYTES / 4096U;

typedef struct {
    uint32_t cpu_id;
    int      launch_rc;
    uint32_t cpuid_eax;
    uint32_t cpuid_ebx;
    uint32_t cpuid_ecx;
    uint32_t cpuid_edx;
    uint64_t ping_out[4];
    int      devirt_done;
} CPU_TEST_RES;

static CPU_TEST_RES g_test_res[HV_MAX_CPUS];

static void discover_pci_and_acpi(HV_GLOBAL *hv) {
    UINTN count = 0;
    EFI_HANDLE *handles = NULL;
    if (g_bs->LocateHandleBuffer(ByProtocol, &g_pci_guid, NULL, &count, &handles) == EFI_SUCCESS && handles) {
        for (UINTN i = 0; i < count; i++) {
            EFI_PCI_IO_PROTOCOL *pci = NULL;
            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_pci_guid, (VOID **)&pci)) || !pci) {
                continue;
            }
            UINTN seg = 0, bus = 0, dev = 0, func = 0;
            pci->GetLocation(pci, &seg, &bus, &dev, &func);
            uint32_t cr = 0;
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x08, 1, &cr);
            uint8_t base = (uint8_t)(cr >> 24);
            uint8_t sub = (uint8_t)((cr >> 16) & 0xFFU);
            uint8_t pi = (uint8_t)((cr >> 8) & 0xFFU);

            if (base == 0x0CU && sub == 0x03U && pi == 0x30U) {
                uint32_t bar0_lo = 0, bar0_hi = 0;
                uint16_t cmd = 0;
                pci->Pci.Read(pci, EfiPciIoWidthUint16, 0x04, 1, &cmd);
                pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x10, 1, &bar0_lo);
                uint64_t bar0 = (uint64_t)(bar0_lo & ~0xFU);
                if ((bar0_lo & 0x6U) == 0x4U) {
                    pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x14, 1, &bar0_hi);
                    bar0 |= ((uint64_t)bar0_hi << 32);
                }
                if (bar0 != 0) {
                    if ((cmd & 0x2U) == 0) {
                        pci->Attributes(pci, EfiPciIoAttributeOperationEnable,
                                        EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL);
                    }
                    volatile uint32_t *mmio = (volatile uint32_t *)(uintptr_t)bar0;
                    XHCI_CONTROLLER_INFO info;
                    memset(&info, 0, sizeof(info));
                    xhci_walk_ext_caps(bar0, mmio[4], &info);
                    if (bus == 0x00 && dev == 0x0D && func == 0x00 && info.has_dbc) {
                        hv->txhc_present = 1;
                        hv->txhc_bar0 = bar0;
                        hv->txhc_dbc_offset = info.dbc_offset;
                        g_txhc_pci = pci;
                    } else if (bus == 0x80 && dev == 0x14 && info.has_dbc) {
                        hv->pch_dbc_offset = info.dbc_offset;
                    }
                }
            } else if (base == 0x0CU && sub == 0x05U && !hv->tco_found) {
                uint32_t tb = 0, tc = 0;
                pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x50, 1, &tb);
                pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x54, 1, &tc);
                hv->tco_found = 1;
                hv->tco_base = tb;
                uint16_t tco_io = (uint16_t)(tb & 0xFFE0U);
                if ((tc & (1U << 8)) && tco_io != 0) {
                    hv->tco1_cnt = inw((uint16_t)(tco_io + 0x08U));
                    hv->tco_locked = (uint8_t)(hv->tco1_cnt & 1U);
                }
            }
        }
        g_bs->FreePool(handles);
    }

    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        if (!efi_guid_eq(&g_st->ConfigurationTable[i].VendorGuid, &g_acpi20_guid)) {
            continue;
        }
        ACPI_RSDP_V2 *rsdp = (ACPI_RSDP_V2 *)g_st->ConfigurationTable[i].VendorTable;
        if (!rsdp || memcmp(rsdp->Signature, "RSD PTR ", 8) != 0 || !rsdp->XsdtAddress) {
            break;
        }
        ACPI_SDT_HEADER *xsdt = (ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
        if (memcmp(xsdt->Signature, "XSDT", 4) != 0 || xsdt->Length < sizeof(ACPI_SDT_HEADER)) {
            break;
        }
        uint32_t entries = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
        const uint8_t *ptrs = (const uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER);
        for (uint32_t j = 0; j < entries; j++) {
            uint64_t entry_pa = 0;
            __builtin_memcpy(&entry_pa, ptrs + (size_t)j * 8U, sizeof(entry_pa));
            if (!entry_pa) continue;
            ACPI_SDT_HEADER *hdr = (ACPI_SDT_HEADER *)(uintptr_t)entry_pa;
            if (memcmp(hdr->Signature, "FACP", 4) == 0 && hdr->Length >= 129U) {
                ACPI_FADT *fadt = (ACPI_FADT *)hdr;
                if (fadt->Flags & ACPI_FADT_RESET_REG_SUP) {
                    hv->acpi_reset_ok = 1;
                    hv->acpi_reset_reg = fadt->ResetReg;
                    hv->acpi_reset_val = fadt->ResetValue;
                }
                break;
            }
        }
        break;
    }
}

static VOID EFIAPI ap_subvert_and_test(VOID *arg) {
    CPU_TEST_RES *res = (CPU_TEST_RES *)arg;
    res->launch_rc = hv_subvert_cpu(g_hv, res->cpu_id);
    if (res->launch_rc == 0) {
        cpuid_ex(OCHV_CPUID_LEAF, 0, &res->cpuid_eax, &res->cpuid_ebx, &res->cpuid_ecx, &res->cpuid_edx);
        asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_PING, 0, 0, res->ping_out);
    }
}

static VOID EFIAPI ap_ping_only(VOID *arg) {
    CPU_TEST_RES *res = (CPU_TEST_RES *)arg;
    if (res->launch_rc == 0) {
        asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_PING, 0, 0, res->ping_out);
    }
}

static VOID EFIAPI ap_devirt(VOID *arg) {
    CPU_TEST_RES *res = (CPU_TEST_RES *)arg;
    if (res->launch_rc == 0 && !res->devirt_done) {
        uint64_t out[4] = { 0 };
        asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_DEVIRT, 0, 0, out);
        res->devirt_done = 1;
    }
}

static void run_wdt_selftest(void) {
    con_puts("\n--- Ring -1 Watchdog Self-Test ---\n");
    uint64_t out[4] = { 0 };
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_ARM, 10000ULL, OCHV_CMD_REBOOT_ACPI, out);
    g_bs->Stall(250000);
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_STATUS, 0, 0, out);
    uint64_t rem1 = out[1];
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_PET, 0, 0, out);
    uint64_t rem2 = out[1];
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_DISARM, 0, 0, out);
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_STATUS, 0, 0, out);
    bool ok = (rem1 > 0 && rem1 < 10000ULL && rem2 >= 9900ULL && (out[0] & 0xFFULL) == 0);
    con_printf("WDT: rem_after_250ms=%ums  rem_after_pet=%ums  armed_after_disarm=%u  [%s]\n",
               (unsigned)rem1, (unsigned)rem2, (unsigned)(out[0] & 0xFFULL), ok ? "PASS" : "FAIL");
}

static uint64_t read_gdt_entry_base(uint64_t gdt_base, uint16_t sel) {
    uint16_t idx = sel & 0xFFF8U;
    if (!gdt_base || idx == 0) return 0;
    const uint8_t *d = (const uint8_t *)(uintptr_t)(gdt_base + idx);
    uint64_t base = (uint64_t)d[2] | ((uint64_t)d[3] << 8) |
                    ((uint64_t)d[4] << 16) | ((uint64_t)d[7] << 24);
    uint8_t type = d[5] & 0x1FU;
    if ((d[5] & 0x10U) == 0 && (type == 0x09U || type == 0x0BU || type == 0x02U)) {
        uint32_t hi = (uint32_t)d[8] | ((uint32_t)d[9] << 8) |
                      ((uint32_t)d[10] << 16) | ((uint32_t)d[11] << 24);
        base |= ((uint64_t)hi << 32);
    }
    return base;
}

static void run_nested_vtx_selftest(void) {
    con_puts("\n--- Nested VT-x (L1->L2 + Shadow EPT02) Self-Test ---\n");
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    cpuid_ex(1, 0, &eax, &ebx, &ecx, &edx);
    if (!((ecx >> 5) & 1U)) {
        con_puts("NESTED FAIL: CPUID.1:ECX[5] (VMX) is 0.\n");
        return;
    }
    uint64_t fc = rdmsr(MSR_IA32_FEATURE_CONTROL);
    if ((fc & (FEAT_CTRL_LOCK | FEAT_CTRL_VMX_OUTSIDE_SMX)) !=
        (FEAT_CTRL_LOCK | FEAT_CTRL_VMX_OUTSIDE_SMX)) {
        con_printf("NESTED FAIL: FEAT_CTRL=0x%016lx\n", fc);
        return;
    }

    uint64_t vmxon12_pa = 0, vmcs12_pa = 0, l2_stk_pa = 0, ept12_pa = 0;
    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, 1, &vmxon12_pa)) ||
        EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, 1, &vmcs12_pa)) ||
        EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, 1, &l2_stk_pa)) ||
        EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, 3, &ept12_pa))) {
        con_puts("NESTED FAIL: AllocatePages failed.\n");
        return;
    }

    memset((void *)(uintptr_t)vmxon12_pa, 0, 4096);
    memset((void *)(uintptr_t)vmcs12_pa, 0, 4096);
    memset((void *)(uintptr_t)l2_stk_pa, 0, 4096);
    memset((void *)(uintptr_t)ept12_pa, 0, 3 * 4096);

    uint32_t rev = (uint32_t)(rdmsr(MSR_IA32_VMX_BASIC) & 0x7FFFFFFFU);
    *(uint32_t *)(uintptr_t)vmxon12_pa = rev;
    *(uint32_t *)(uintptr_t)vmcs12_pa = rev;

    /* Minimal identity EPT12 covering 0..1TB (1 PML4 + 2 PDPTs of 1GB WB pages) */
    uint64_t *pml4 = (uint64_t *)(uintptr_t)ept12_pa;
    for (uint64_t p = 0; p < 2ULL; p++) {
        uint64_t pdpt_pa = ept12_pa + (p + 1ULL) * 4096ULL;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)pdpt_pa;
        pml4[p] = pdpt_pa | EPT_RWX;
        for (uint64_t j = 0; j < 512ULL; j++) {
            uint64_t addr = ((p << 9) | j) * 0x40000000ULL;
            pdpt[j] = addr | EPT_RWX | EPT_MEMTYPE_WB | EPT_LARGE_PAGE;
        }
    }
    uint64_t eptp12 = ept12_pa | (3ULL << 3) | 6ULL;

    uint64_t orig_cr4 = read_cr4();
    write_cr4(orig_cr4 | CR4_VMXE);

    int rc = asm_vmxon(&vmxon12_pa);
    if (rc != 0) {
        con_printf("NESTED FAIL: L1 VMXON rc=%d\n", rc);
        goto out_cr4;
    }
    rc = asm_vmclear(&vmcs12_pa);
    if (rc != 0) {
        con_printf("NESTED FAIL: L1 VMCLEAR rc=%d\n", rc);
        asm_vmxoff();
        goto out_cr4;
    }
    rc = asm_vmptrld(&vmcs12_pa);
    if (rc != 0) {
        con_printf("NESTED FAIL: L1 VMPTRLD rc=%d\n", rc);
        asm_vmxoff();
        goto out_cr4;
    }

    DESC_PTR gdtr, idtr;
    read_gdtr(&gdtr);
    read_idtr(&idtr);
    uint16_t cs = read_cs();
    uint16_t ss = read_ss();
    uint16_t ds = read_ds();
    uint16_t es = read_es();
    uint16_t fs = read_fs();
    uint16_t gs = read_gs();
    uint16_t tr = read_tr();
    uint64_t efer = rdmsr(MSR_IA32_EFER);
    uint64_t pat = rdmsr(MSR_IA32_PAT);
    uint64_t cr0 = read_cr0();
    uint64_t cr3 = read_cr3();
    uint64_t cr4 = read_cr4();

    /* Controls: Secondary + EPT + IA-32e host & guest */
    vmcs_write(VMCS_PIN_BASED_VM_EXEC_CONTROL, 0);
    vmcs_write(VMCS_CPU_BASED_VM_EXEC_CONTROL, CPU_BASED_ACTIVATE_SECONDARY);
    vmcs_write(VMCS_SECONDARY_VM_EXEC_CONTROL, SECONDARY_ENABLE_EPT);
    vmcs_write(VMCS_VM_EXIT_CONTROLS,
               VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_PAT | VM_EXIT_LOAD_IA32_EFER);
    vmcs_write(VMCS_VM_ENTRY_CONTROLS,
               VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_PAT | VM_ENTRY_LOAD_IA32_EFER);
    vmcs_write(VMCS_EPT_POINTER, eptp12);
    vmcs_write(VMCS_VMCS_LINK_POINTER, 0xFFFFFFFFFFFFFFFFULL);

    /* L2 Guest state */
    vmcs_write(VMCS_GUEST_CS_SELECTOR, cs); vmcs_write(VMCS_GUEST_CS_LIMIT, 0xFFFFFFFFU); vmcs_write(VMCS_GUEST_CS_AR_BYTES, 0xA09BU); vmcs_write(VMCS_GUEST_CS_BASE, 0);
    vmcs_write(VMCS_GUEST_SS_SELECTOR, ss); vmcs_write(VMCS_GUEST_SS_LIMIT, 0xFFFFFFFFU); vmcs_write(VMCS_GUEST_SS_AR_BYTES, 0xC093U); vmcs_write(VMCS_GUEST_SS_BASE, 0);
    vmcs_write(VMCS_GUEST_DS_SELECTOR, 0);  vmcs_write(VMCS_GUEST_DS_LIMIT, 0);           vmcs_write(VMCS_GUEST_DS_AR_BYTES, 0x10000U); vmcs_write(VMCS_GUEST_DS_BASE, 0);
    vmcs_write(VMCS_GUEST_ES_SELECTOR, 0);  vmcs_write(VMCS_GUEST_ES_LIMIT, 0);           vmcs_write(VMCS_GUEST_ES_AR_BYTES, 0x10000U); vmcs_write(VMCS_GUEST_ES_BASE, 0);
    vmcs_write(VMCS_GUEST_FS_SELECTOR, 0);  vmcs_write(VMCS_GUEST_FS_LIMIT, 0);           vmcs_write(VMCS_GUEST_FS_AR_BYTES, 0x10000U); vmcs_write(VMCS_GUEST_FS_BASE, 0);
    vmcs_write(VMCS_GUEST_GS_SELECTOR, 0);  vmcs_write(VMCS_GUEST_GS_LIMIT, 0);           vmcs_write(VMCS_GUEST_GS_AR_BYTES, 0x10000U); vmcs_write(VMCS_GUEST_GS_BASE, 0);
    vmcs_write(VMCS_GUEST_LDTR_SELECTOR, 0); vmcs_write(VMCS_GUEST_LDTR_LIMIT, 0);        vmcs_write(VMCS_GUEST_LDTR_AR_BYTES, 0x10000U); vmcs_write(VMCS_GUEST_LDTR_BASE, 0);
    vmcs_write(VMCS_GUEST_TR_SELECTOR, 0);  vmcs_write(VMCS_GUEST_TR_LIMIT, 0x67U);       vmcs_write(VMCS_GUEST_TR_AR_BYTES, 0x008BU); vmcs_write(VMCS_GUEST_TR_BASE, 0);
    vmcs_write(VMCS_GUEST_GDTR_BASE, gdtr.base); vmcs_write(VMCS_GUEST_GDTR_LIMIT, gdtr.limit);
    vmcs_write(VMCS_GUEST_IDTR_BASE, idtr.base); vmcs_write(VMCS_GUEST_IDTR_LIMIT, idtr.limit);
    vmcs_write(VMCS_GUEST_CR0, cr0);
    vmcs_write(VMCS_GUEST_CR3, cr3);
    vmcs_write(VMCS_GUEST_CR4, cr4);
    vmcs_write(VMCS_GUEST_RFLAGS, 0x2ULL);
    vmcs_write(VMCS_GUEST_RIP, (uint64_t)(uintptr_t)asm_l2_test_guest);
    vmcs_write(VMCS_GUEST_RSP, l2_stk_pa + 4096ULL - 16ULL);
    vmcs_write(VMCS_GUEST_IA32_EFER, efer);
    vmcs_write(VMCS_GUEST_IA32_PAT, pat);
    vmcs_write(VMCS_GUEST_ACTIVITY_STATE, GUEST_ACTIVITY_ACTIVE);

    /* L1 Host state (restored when L2 exits back to L1) */
    vmcs_write(VMCS_HOST_CS_SELECTOR, cs);
    vmcs_write(VMCS_HOST_SS_SELECTOR, ss);
    vmcs_write(VMCS_HOST_DS_SELECTOR, ds);
    vmcs_write(VMCS_HOST_ES_SELECTOR, es);
    vmcs_write(VMCS_HOST_FS_SELECTOR, fs);
    vmcs_write(VMCS_HOST_GS_SELECTOR, gs);
    vmcs_write(VMCS_HOST_TR_SELECTOR, tr);
    vmcs_write(VMCS_HOST_TR_BASE, tr ? read_gdt_entry_base(gdtr.base, tr) : 0);
    vmcs_write(VMCS_HOST_FS_BASE, rdmsr(MSR_IA32_FS_BASE));
    vmcs_write(VMCS_HOST_GS_BASE, rdmsr(MSR_IA32_GS_BASE));
    vmcs_write(VMCS_HOST_GDTR_BASE, gdtr.base);
    vmcs_write(VMCS_HOST_IDTR_BASE, idtr.base);
    vmcs_write(VMCS_HOST_CR0, cr0);
    vmcs_write(VMCS_HOST_CR3, cr3);
    vmcs_write(VMCS_HOST_CR4, cr4);
    vmcs_write(VMCS_HOST_IA32_EFER, efer);
    vmcs_write(VMCS_HOST_IA32_PAT, pat);

    /* Verify VMREAD/VMWRITE round-trip before launching L2 */
    uint64_t exp_rip = (uint64_t)(uintptr_t)asm_l2_test_guest;
    uint64_t got_rip = vmcs_read(VMCS_GUEST_RIP);
    uint64_t got_eptp = vmcs_read(VMCS_EPT_POINTER);
    if (got_rip != exp_rip || got_eptp != eptp12) {
        con_printf("NESTED FAIL: VMCS12 rw mismatch rip=0x%016lx(exp 0x%016lx) eptp=0x%016lx(exp 0x%016lx)\n",
                   got_rip, exp_rip, got_eptp, eptp12);
        asm_vmclear(&vmcs12_pa);
        asm_vmxoff();
        goto out_cr4;
    }

    uint64_t out_rax = 0, out_reason = 0;
    rc = asm_l1_nested_run(vmcs12_pa, &out_rax, &out_reason);
    uint64_t vm_err = (rc != 0) ? vmcs_read(VMCS_VM_INSTRUCTION_ERROR) : 0;

    asm_vmclear(&vmcs12_pa);
    asm_vmxoff();

    bool pass = (rc == 0 && (out_reason & 0xFFFFU) == EXIT_REASON_VMCALL &&
                 out_rax == 0x12345678ABCDEF01ULL);
    if (rc != 0) {
        con_printf("NESTED VT-x (L1->L2 + Shadow EPT02): rc=%d vm_err=%u exit=%u rax=0x%016lx [FAIL]\n",
                   rc, (unsigned)vm_err, (unsigned)(out_reason & 0xFFFFU), out_rax);
    } else {
        con_printf("NESTED VT-x (L1->L2 + Shadow EPT02): rc=%d exit=%u rax=0x%016lx [%s]\n",
                   rc, (unsigned)(out_reason & 0xFFFFU), out_rax, pass ? "PASS" : "FAIL");
    }
    con_printf("  (EPT02 fills=%u nested_entries=%u nested_exits=%u)\n",
               g_hv->vcpus[0].nested.ept02_fills,
               g_hv->vcpus[0].nested.nested_entries,
               g_hv->vcpus[0].nested.nested_exits);

out_cr4:
    write_cr4(orig_cr4);
    g_bs->FreePages(ept12_pa, 3);
    g_bs->FreePages(l2_stk_pa, 1);
    g_bs->FreePages(vmcs12_pa, 1);
    g_bs->FreePages(vmxon12_pa, 1);
}

static void print_cpu_stats(UINTN total_cpus) {
    con_puts("\n--- Live 20-Core Ring -1 Status ---\n");
    for (UINTN i = 0; i < total_cpus; i++) {
        if (i == 0) {
            ap_ping_only(&g_test_res[0]);
        } else if (g_mp) {
            BOOLEAN fin = 0;
            g_mp->StartupThisAP(g_mp, ap_ping_only, i, NULL, 1000000, &g_test_res[i], &fin);
        }
        CPU_TEST_RES *r = &g_test_res[i];
        con_printf("  CPU%02u: launch=%d cpuid=0x%08x pong=0x%08x preempt=%u total_exits=%u\n",
                   (unsigned)i, r->launch_rc, r->cpuid_eax, (unsigned)r->ping_out[0],
                   (unsigned)r->ping_out[2], (unsigned)r->ping_out[3]);
    }
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    (void)ImageHandle;
    g_st = SystemTable;
    g_bs = SystemTable->BootServices;

    if (g_bs->SetWatchdogTimer) {
        g_bs->SetWatchdogTimer(0, 0, 0, NULL);
    }

    con_init(SystemTable);
    con_clear();
    con_puts("OC-HV Milestone 1+2 Self-Test (20-Core L0 VT-x + Ring -1 TXHC DbC)\n");
    con_puts("------------------------------------------------------------------\n");

    UINTN total_cpus = 1, enabled = 1, bsp_idx = 0;
    if (g_bs->LocateProtocol(&g_mp_guid, NULL, (VOID **)&g_mp) == EFI_SUCCESS && g_mp) {
        g_mp->GetNumberOfProcessors(g_mp, &total_cpus, &enabled);
        g_mp->WhoAmI(g_mp, &bsp_idx);
        if (total_cpus > HV_MAX_CPUS) total_cpus = HV_MAX_CPUS;
    }

    g_hv_pages = (sizeof(HV_GLOBAL) + 4095U) / 4096U;
    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, g_hv_pages, &g_hv_pa))) {
        con_puts("ERROR: AllocatePages failed.\n");
        return EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiBootServicesData, g_pool_pages, &g_pool_pa))) {
        g_bs->FreePages(g_hv_pa, g_hv_pages);
        con_puts("ERROR: AllocatePages failed.\n");
        return EFI_DEVICE_ERROR;
    }
    g_dbc_dma_pa = 0xFFFFFFFFULL;
    EFI_STATUS dma_st = g_bs->AllocatePages(AllocateMaxAddress, EfiBootServicesData,
                                            g_dbc_dma_pages, &g_dbc_dma_pa);

    g_hv = (HV_GLOBAL *)(uintptr_t)g_hv_pa;
    memset(g_hv, 0, g_hv_pages * 4096U);
    memset(g_test_res, 0, sizeof(g_test_res));
    g_hv->cpu_count = (uint32_t)total_cpus;

    if (dma_st == EFI_SUCCESS) {
        g_hv->dbc_dma_va = (uint8_t *)(uintptr_t)g_dbc_dma_pa;
        g_hv->dbc_dma_pa = g_dbc_dma_pa;
    }

    discover_pci_and_acpi(g_hv);
    con_printf("CPUs=%u BSP=%u TXHC=%s BAR0=0x%016lx DbC_off=0x%x ACPI_RST=%u(0x%lx=0x%02x)\n",
               (unsigned)total_cpus, (unsigned)bsp_idx,
               g_hv->txhc_present ? "OK" : "NO",
               g_hv->txhc_bar0, g_hv->txhc_dbc_offset,
               g_hv->acpi_reset_ok, g_hv->acpi_reset_reg.Address, g_hv->acpi_reset_val);

    int irc = hv_init_global(g_hv, (void *)(uintptr_t)g_pool_pa, g_pool_pa, (uint32_t)g_pool_pages,
                             g_hv, g_hv_pa, (uint64_t)g_hv_pages * 4096ULL);
    if (irc != 0) {
        con_printf("ERROR: hv_init_global failed: %d\n", irc);
        goto cleanup_mem;
    }
    con_printf("HV init OK: HostCR3=0x%016lx EPTP=0x%016lx pool_used=%u/%u pages\n",
               g_hv->host_cr3_pa, g_hv->eptp, g_hv->pool_used_pages, g_hv->pool_total_pages);

    /* Subvert BSP and all APs, testing CPUID signature + VMCALL(PING) in guest */
    UINTN passed = 0;
    for (UINTN i = 0; i < total_cpus; i++) {
        g_test_res[i].cpu_id = (uint32_t)i;
        g_test_res[i].launch_rc = -1;
        if (i == bsp_idx) {
            ap_subvert_and_test(&g_test_res[i]);
        } else if (g_mp) {
            EFI_PROCESSOR_INFORMATION pi;
            memset(&pi, 0, sizeof(pi));
            if (g_mp->GetProcessorInfo(g_mp, i, &pi) == EFI_SUCCESS &&
                (pi.StatusFlag & PROCESSOR_ENABLED_BIT)) {
                BOOLEAN fin = 0;
                g_mp->StartupThisAP(g_mp, ap_subvert_and_test, i, NULL, 2000000, &g_test_res[i], &fin);
            }
        }
        CPU_TEST_RES *r = &g_test_res[i];
        if (r->launch_rc == 0 && r->cpuid_eax == 0x5648434FU && r->ping_out[0] == 0x474E4F50ULL) {
            passed++;
        } else {
            con_printf("  [FAIL] CPU%02u launch=%d cpuid=0x%08x pong=0x%08x\n",
                       (unsigned)i, r->launch_rc, r->cpuid_eax, (unsigned)r->ping_out[0]);
        }
    }

    /* Count P/E cores from probed vCPUs */
    for (UINTN i = 0; i < total_cpus; i++) {
        if (g_hv->vcpus[i].core_type == CPU_CORE_TYPE_CORE) g_hv->p_core_count++;
        else if (g_hv->vcpus[i].core_type == CPU_CORE_TYPE_ATOM) g_hv->e_core_count++;
    }

    /* Wait 300ms to confirm VMX Preemption Timer fires in Ring -1 */
    g_bs->Stall(300000);
    ap_ping_only(&g_test_res[bsp_idx]);

    con_printf("\nRESULT: %u/%u cores subverted & passed CPUID/VMCALL.\n",
               (unsigned)passed, (unsigned)total_cpus);
    con_printf("BSP Preemption Timer exits after 300ms: %u (total exits=%u)\n",
               (unsigned)g_test_res[bsp_idx].ping_out[2],
               (unsigned)g_test_res[bsp_idx].ping_out[3]);

    if (g_test_res[bsp_idx].launch_rc == 0) {
        run_wdt_selftest();
        run_nested_vtx_selftest();
    } else {
        con_puts("\nSKIP WDT/Nested self-tests: BSP failed to subvert.\n");
    }

    for (;;) {
        con_puts("\n=== Actions ===\n");
        con_puts("  [D] Start Ring -1 TXHC DbC Server (polled inside Preemption Timer)\n");
        con_puts("  [S] Print live 20-core VM-Exit counters\n");
        con_puts("  [Q]/[ESC] Devirtualize all cores (VMXOFF) & exit to OpenCore\n> ");

        EFI_INPUT_KEY key;
        con_wait_key(&key);
        if (key.ScanCode == SCAN_ESC || key.UnicodeChar == 'q' || key.UnicodeChar == 'Q') {
            con_puts("devirt\n");
            break;
        }
        if (key.UnicodeChar == 's' || key.UnicodeChar == 'S') {
            con_puts("S\n");
            print_cpu_stats(total_cpus);
        } else if (key.UnicodeChar == 'd' || key.UnicodeChar == 'D') {
            con_puts("D\n");
            if (!g_hv->txhc_present || !g_txhc_pci || !g_hv->dbc_dma_va) {
                con_puts("TXHC DbC or DMA arena unavailable.\n");
                continue;
            }
            g_txhc_pci->Attributes(g_txhc_pci, EfiPciIoAttributeOperationEnable,
                                   EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_BUS_MASTER, NULL);
            if (hv_start_ring_minus1_dbc(g_hv) != 0) {
                con_puts("hv_start_ring_minus1_dbc failed.\n");
                continue;
            }
            con_printf("Ring -1 DbC active on TXHC 00:0D.0 (off=0x%x). L1 is now idling; press [ESC] to stop.\n",
                       g_hv->txhc_dbc_offset);
            uint32_t last_ctrl = 0xFFFFFFFFU;
            for (;;) {
                if (g_hv->dbc.last_dcctrl != last_ctrl) {
                    last_ctrl = g_hv->dbc.last_dcctrl;
                    con_printf("[Ring-1 DbC] DCCTRL=0x%08x DCST=0x%08x DCPORTSC=0x%08x cfg=%u\n",
                               g_hv->dbc.last_dcctrl, g_hv->dbc.last_dcst,
                               g_hv->dbc.last_dcportsc, (unsigned)g_hv->dbc.configured);
                }
                EFI_INPUT_KEY k2;
                if (con_try_read_key(&k2) && k2.ScanCode == SCAN_ESC) {
                    break;
                }
                g_bs->Stall(10000);
            }
            hv_stop_ring_minus1_dbc(g_hv);
            con_puts("[Ring-1 DbC] Stopped.\n");
        } else {
            con_puts("\n");
        }
    }

    /* Cleanly devirtualize APs first, then BSP */
    bool all_devirt = true;
    for (UINTN i = 0; i < total_cpus; i++) {
        if (i == bsp_idx) continue;
        if (g_test_res[i].launch_rc == 0) {
            BOOLEAN fin = 0;
            EFI_STATUS ast = EFI_UNSUPPORTED;
            if (g_mp) {
                ast = g_mp->StartupThisAP(g_mp, ap_devirt, i, NULL, 1000000, &g_test_res[i], &fin);
            }
            if (EFI_ERROR(ast) || !fin || !g_test_res[i].devirt_done || g_hv->vcpus[i].subverted) {
                all_devirt = false;
                con_printf("WARNING: AP%u did not confirm VMXOFF (st=0x%lx fin=%u done=%d).\n",
                           (unsigned)i, (unsigned long)ast, (unsigned)fin, g_test_res[i].devirt_done);
            }
        }
    }
    ap_devirt(&g_test_res[bsp_idx]);
    if (g_test_res[bsp_idx].launch_rc == 0 &&
        (!g_test_res[bsp_idx].devirt_done || g_hv->vcpus[bsp_idx].subverted)) {
        all_devirt = false;
    }
    if (!all_devirt) {
        con_puts("WARNING: skipping page pool free because at least one core did not confirm VMXOFF.\n");
        return EFI_DEVICE_ERROR;
    }
    con_puts("All cores devirtualized (VMXOFF). Returning to OpenCore.\n");

cleanup_mem:
    if (dma_st == EFI_SUCCESS) {
        g_bs->FreePages(g_dbc_dma_pa, g_dbc_dma_pages);
    }
    g_bs->FreePages(g_pool_pa, g_pool_pages);
    g_bs->FreePages(g_hv_pa, g_hv_pages);
    return EFI_SUCCESS;
}
