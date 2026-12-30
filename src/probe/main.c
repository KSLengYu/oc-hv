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

extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
extern int memcmp(const void *a, const void *b, size_t n);

static EFI_GUID g_mp_guid = EFI_MP_SERVICES_PROTOCOL_GUID;
static EFI_GUID g_pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
static EFI_GUID g_acpi20_guid = EFI_ACPI_20_TABLE_GUID;
static EFI_GUID g_loaded_img_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID g_sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static EFI_GUID g_hii_guid = EFI_HII_DATABASE_PROTOCOL_GUID;

/* Verified IFR VarStore GUIDs & offsets from 255HX Insyde DXE FV + NVRAM dump */
static EFI_GUID g_sa_setup_guid  = { 0x72c5e28c, 0x7783, 0x43a1, { 0x87, 0x67, 0xfa, 0xd7, 0x3f, 0xcc, 0xaf, 0xa4 } };
static EFI_GUID g_pch_setup_guid = { 0x4570b7f1, 0xade8, 0x4943, { 0x8d, 0xc3, 0x40, 0x64, 0x72, 0x84, 0x23, 0x84 } };
static EFI_GUID g_setup_guid     = { 0xec87d643, 0xeba4, 0x4bb5, { 0xa1, 0xe5, 0x3f, 0x3e, 0x36, 0xb2, 0x0d, 0xa9 } };

#define SA_SETUP_SIZE        764U
#define SA_TCSS_XHCI_OFF     0xB6U
#define SA_TCSS_XDCI_OFF     0xB7U

#define PCH_SETUP_SIZE       6082U
#define PCH_XDCI_OFF         0x59U

#define SETUP_SIZE           3117U
#define SETUP_USBC_DRS_DIS   0xB12U

static EFI_HANDLE g_image_handle = NULL;
static EFI_SYSTEM_TABLE *g_st = NULL;
static EFI_BOOT_SERVICES *g_bs = NULL;

static CPU_VMX_INFO g_cpus[MAX_PROBED_CPUS];
static uint32_t g_cpu_count = 0;
static uint32_t g_p_cores = 0;
static uint32_t g_e_cores = 0;
static uint32_t g_vmx_mismatch = 0;

#define MAX_XHCI_CTLS 8U
static XHCI_CONTROLLER_INFO g_xhci[MAX_XHCI_CTLS];
static EFI_PCI_IO_PROTOCOL *g_xhci_pci[MAX_XHCI_CTLS];
static uint32_t g_xhci_count = 0;

static bool g_tco_found = false;
static bool g_tco_locked = false;
static uint32_t g_tco_base = 0;
static uint32_t g_tco_ctl = 0;
static uint32_t g_tco1_cnt = 0;

static bool g_acpi_reset_ok = false;
static ACPI_GAS g_acpi_reset_reg;
static uint8_t g_acpi_reset_val = 0;

static uint32_t pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off) {
    uint32_t addr = 0x80000000U |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)(dev & 0x1FU) << 11) |
                    ((uint32_t)(func & 0x07U) << 8) |
                    ((uint32_t)off & 0xFCU);
    outl(0x0CF8U, addr);
    return inl(0x0CFCU);
}

static char to_lower_ascii(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    return c;
}

static bool ascii_icontains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char *h = hay; *h; h++) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && to_lower_ascii(*a) == to_lower_ascii(*b)) {
            a++;
            b++;
        }
        if (*b == '\0') return true;
    }
    return false;
}

static void char16_to_ascii(const CHAR16 *src, char *dst, size_t cap) {
    if (cap == 0) return;
    size_t i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) {
            CHAR16 ch = src[i];
            dst[i] = (ch >= 0x20 && ch <= 0x7E) ? (char)ch : '?';
            i++;
        }
    }
    dst[i] = '\0';
}

static void ascii_to_char16(const char *src, CHAR16 *dst, size_t cap) {
    if (cap == 0) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = (CHAR16)(uint8_t)src[i];
        i++;
    }
    dst[i] = 0;
}

static bool is_interesting_var(const char *name) {
    return ascii_icontains(name, "setup") ||
           ascii_icontains(name, "pch") ||
           ascii_icontains(name, "tcss") ||
           ascii_icontains(name, "xdci") ||
           ascii_icontains(name, "usb") ||
           ascii_icontains(name, "sa") ||
           ascii_icontains(name, "cpu") ||
           ascii_icontains(name, "lenovo");
}

static bool is_dump_var(const char *name) {
    return is_interesting_var(name) ||
           ascii_icontains(name, "si") ||
           ascii_icontains(name, "me") ||
           ascii_icontains(name, "custom");
}

static int fmt_hex(char *dst, size_t cap, uint64_t val, int width, bool upper) {
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[16];
    int len = 0;
    if (val == 0) {
        tmp[len++] = '0';
    } else {
        while (val != 0 && len < 16) {
            tmp[len++] = digs[val & 0xFU];
            val >>= 4;
        }
    }
    while (len < width && len < 16) tmp[len++] = '0';
    int out = 0;
    for (int i = len - 1; i >= 0 && (size_t)out < cap; i--) {
        dst[out++] = tmp[i];
    }
    return out;
}

static void fmt_guid(const EFI_GUID *g, char *out, size_t cap) {
    if (cap < 37) {
        if (cap > 0) out[0] = '\0';
        return;
    }
    int p = 0;
    p += fmt_hex(out + p, cap - (size_t)p, g->Data1, 8, false);
    out[p++] = '-';
    p += fmt_hex(out + p, cap - (size_t)p, g->Data2, 4, false);
    out[p++] = '-';
    p += fmt_hex(out + p, cap - (size_t)p, g->Data3, 4, false);
    out[p++] = '-';
    p += fmt_hex(out + p, cap - (size_t)p, g->Data4[0], 2, false);
    p += fmt_hex(out + p, cap - (size_t)p, g->Data4[1], 2, false);
    out[p++] = '-';
    for (int i = 2; i < 8; i++) {
        p += fmt_hex(out + p, cap - (size_t)p, g->Data4[i], 2, false);
    }
    out[p] = '\0';
}

static int fmt_dec(char *dst, size_t cap, uint64_t val) {
    char tmp[24];
    int len = 0;
    if (val == 0) tmp[len++] = '0';
    else {
        while (val != 0 && len < 24) {
            tmp[len++] = (char)('0' + (val % 10ULL));
            val /= 10ULL;
        }
    }
    int out = 0;
    for (int i = len - 1; i >= 0 && (size_t)out < cap; i--) {
        dst[out++] = tmp[i];
    }
    return out;
}

static int append_str(char *dst, size_t cap, int pos, const char *s) {
    while (*s && (size_t)pos + 1 < cap) {
        dst[pos++] = *s++;
    }
    dst[pos] = '\0';
    return pos;
}

static const char *vmx_msr_name(uint32_t idx) {
    static const char *kNames[VMX_MSR_COUNT] = {
        "VMX_BASIC",
        "PINBASED_CTLS",
        "PROCBASED_CTLS",
        "EXIT_CTLS",
        "ENTRY_CTLS",
        "VMX_MISC",
        "CR0_FIXED0",
        "CR0_FIXED1",
        "CR4_FIXED0",
        "CR4_FIXED1",
        "VMCS_ENUM",
        "PROCBASED_CTLS2",
        "EPT_VPID_CAP",
        "TRUE_PINBASED",
        "TRUE_PROCBASED",
        "TRUE_EXIT",
        "TRUE_ENTRY",
        "VMFUNC",
        "PROCBASED_CTLS3",
    };
    return (idx < VMX_MSR_COUNT) ? kNames[idx] : "?";
}

static void probe_current_cpu(CPU_VMX_INFO *info) {
    uint32_t eax, ebx, ecx, edx;
    cpuid_ex(1, 0, &eax, &ebx, &ecx, &edx);
    info->apic_id = (ebx >> 24) & 0xFFU;
    info->vmx_supported = (ecx >> 5) & 1U;

    uint32_t max_leaf = 0;
    cpuid_ex(0, 0, &max_leaf, NULL, NULL, NULL);
    if (max_leaf >= 0x1AU) {
        cpuid_ex(0x1A, 0, &eax, &ebx, &ecx, &edx);
        info->core_type = (eax >> 24) & 0xFFU;
    } else {
        info->core_type = CPU_CORE_TYPE_UNKNOWN;
    }

    if (info->vmx_supported) {
        info->feature_control = rdmsr(MSR_IA32_FEATURE_CONTROL);
        for (uint32_t i = 0; i < 18U; i++) {
            info->vmx_msrs[i] = rdmsr(MSR_IA32_VMX_BASIC + i);
        }
        uint32_t proc_hi = (uint32_t)(info->vmx_msrs[2] >> 32);
        if (proc_hi & (1U << 17)) {
            info->has_proc3 = 1;
            info->vmx_msrs[18] = rdmsr(MSR_IA32_VMX_PROCBASED_CTLS3);
        } else {
            info->has_proc3 = 0;
            info->vmx_msrs[18] = 0;
        }
    }
    info->valid = 1;
}

static VOID EFIAPI ap_probe_proc(VOID *arg) {
    CPU_VMX_INFO *info = (CPU_VMX_INFO *)arg;
    if (info) {
        probe_current_cpu(info);
    }
}

static void scan_cpus(void) {
    memset(g_cpus, 0, sizeof(g_cpus));
    g_cpu_count = 0;
    g_p_cores = 0;
    g_e_cores = 0;
    g_vmx_mismatch = 0;

    EFI_MP_SERVICES_PROTOCOL *mp = NULL;
    EFI_STATUS st = g_bs->LocateProtocol(&g_mp_guid, NULL, (VOID **)&mp);
    if (EFI_ERROR(st) || !mp) {
        con_puts("[CPU] EFI_MP_SERVICES_PROTOCOL not found; probing BSP only.\n");
        g_cpus[0].proc_index = 0;
        probe_current_cpu(&g_cpus[0]);
        g_cpu_count = 1;
    } else {
        UINTN total = 0, enabled = 0, bsp_idx = 0;
        st = mp->GetNumberOfProcessors(mp, &total, &enabled);
        if (EFI_ERROR(st) || total == 0) total = 1;
        if (total > MAX_PROBED_CPUS) total = MAX_PROBED_CPUS;
        mp->WhoAmI(mp, &bsp_idx);
        g_cpu_count = (uint32_t)total;

        for (UINTN i = 0; i < total; i++) {
            g_cpus[i].proc_index = (uint32_t)i;
            if (i == bsp_idx) {
                probe_current_cpu(&g_cpus[i]);
            } else {
                EFI_PROCESSOR_INFORMATION pi;
                memset(&pi, 0, sizeof(pi));
                if (mp->GetProcessorInfo(mp, i, &pi) == EFI_SUCCESS &&
                    (pi.StatusFlag & PROCESSOR_ENABLED_BIT)) {
                    BOOLEAN finished = 0;
                    mp->StartupThisAP(mp, ap_probe_proc, i, NULL, 1000000, &g_cpus[i], &finished);
                }
            }
        }
    }

    for (uint32_t i = 0; i < g_cpu_count; i++) {
        if (!g_cpus[i].valid) continue;
        if (g_cpus[i].core_type == CPU_CORE_TYPE_CORE) g_p_cores++;
        else if (g_cpus[i].core_type == CPU_CORE_TYPE_ATOM) g_e_cores++;
    }

    con_printf("=== [1] CPU & VMX ===\n");
    con_printf("CPUs=%u (P=%u, E=%u) ", g_cpu_count, g_p_cores, g_e_cores);
    CPU_VMX_INFO *bsp = &g_cpus[0];
    uint64_t fc = bsp->feature_control;
    con_printf("VMX=%u FEAT_CTRL=0x%lx [L=%u O=%u]\n",
               bsp->vmx_supported, fc,
               (unsigned)(fc & 1U), (unsigned)((fc >> 2) & 1U));
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        CPU_VMX_INFO *c = &g_cpus[i];
        if (!c->valid) continue;
        if (c->vmx_supported != bsp->vmx_supported || c->feature_control != bsp->feature_control) {
            g_vmx_mismatch = 1;
        }
        for (uint32_t m = 0; m < VMX_MSR_COUNT; m++) {
            if (c->vmx_msrs[m] != bsp->vmx_msrs[m]) {
                g_vmx_mismatch = 1;
                con_printf("  [DIFF] CPU%u %s=0x%016lx\n", i, vmx_msr_name(m), c->vmx_msrs[m]);
            }
        }
    }
    if (!g_vmx_mismatch) {
        con_puts("  All cores have IDENTICAL VMX MSRs.\n");
    }
}

static void scan_pci_devices(void) {
    memset(g_xhci, 0, sizeof(g_xhci));
    memset(g_xhci_pci, 0, sizeof(g_xhci_pci));
    g_xhci_count = 0;
    g_tco_found = false;
    g_tco_locked = false;
    g_tco_base = 0;
    g_tco_ctl = 0;
    g_tco1_cnt = 0;

    con_puts("\n=== [2] PCI xHCI/DbC & SMBus/TCO ===\n");

    UINTN handle_count = 0;
    EFI_HANDLE *handles = NULL;
    EFI_STATUS st = g_bs->LocateHandleBuffer(ByProtocol, &g_pci_guid, NULL, &handle_count, &handles);
    if (EFI_ERROR(st) || !handles) {
        con_printf("LocateHandleBuffer(PciIo) failed: 0x%016lx\n", st);
        return;
    }

    for (UINTN i = 0; i < handle_count; i++) {
        EFI_PCI_IO_PROTOCOL *pci = NULL;
        if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_pci_guid, (VOID **)&pci)) || !pci) {
            continue;
        }
        UINTN seg = 0, bus = 0, dev = 0, func = 0;
        pci->GetLocation(pci, &seg, &bus, &dev, &func);

        uint32_t id = 0, class_rev = 0;
        pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x00, 1, &id);
        pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x08, 1, &class_rev);
        uint16_t vid = (uint16_t)(id & 0xFFFFU);
        uint16_t did = (uint16_t)(id >> 16);
        uint8_t base_cc = (uint8_t)(class_rev >> 24);
        uint8_t sub_cc = (uint8_t)((class_rev >> 16) & 0xFFU);
        uint8_t progif = (uint8_t)((class_rev >> 8) & 0xFFU);

        /* xHCI controller: 0x0C / 0x03 / 0x30 */
        if (base_cc == 0x0CU && sub_cc == 0x03U && progif == 0x30U && g_xhci_count < MAX_XHCI_CTLS) {
            XHCI_CONTROLLER_INFO *x = &g_xhci[g_xhci_count];
            g_xhci_pci[g_xhci_count] = pci;
            x->segment = (uint16_t)seg;
            x->bus = (uint8_t)bus;
            x->dev = (uint8_t)dev;
            x->func = (uint8_t)func;
            x->vendor_id = vid;
            x->device_id = did;

            uint16_t cmd = 0;
            pci->Pci.Read(pci, EfiPciIoWidthUint16, 0x04, 1, &cmd);
            x->pci_cmd = cmd;

            uint32_t bar0_lo = 0, bar0_hi = 0;
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x10, 1, &bar0_lo);
            uint64_t bar0 = (uint64_t)(bar0_lo & ~0xFU);
            if ((bar0_lo & 0x6U) == 0x4U) {
                pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x14, 1, &bar0_hi);
                bar0 |= ((uint64_t)bar0_hi << 32);
            }
            x->bar0 = bar0;

            if (bar0 != 0) {
                if ((cmd & 0x2U) == 0) {
                    pci->Attributes(pci, EfiPciIoAttributeOperationEnable,
                                    EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL);
                    pci->Pci.Read(pci, EfiPciIoWidthUint16, 0x04, 1, &x->pci_cmd);
                }
                volatile uint32_t *mmio = (volatile uint32_t *)(uintptr_t)bar0;
                uint32_t cap0 = mmio[0];
                x->caplength = (uint8_t)(cap0 & 0xFFU);
                x->hciversion = (uint16_t)(cap0 >> 16);
                x->hcsparams1 = mmio[1];
                x->hccparams1 = mmio[4];
                xhci_walk_ext_caps(bar0, x->hccparams1, x);
            }

            con_printf("[%u] xHCI %02x:%02x.%x %04x:%04x BAR0=0x%lx DbC=%s@0x%x\n",
                       g_xhci_count, bus, dev, func, vid, did, x->bar0,
                       x->has_dbc ? "YES" : "NO", x->dbc_offset);
            g_xhci_count++;
        }

        /* SMBus / TCO controller: 0x0C / 0x05 */
        if (base_cc == 0x0CU && sub_cc == 0x05U && !g_tco_found) {
            g_tco_found = true;
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x50, 1, &g_tco_base);
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x54, 1, &g_tco_ctl);
            uint16_t tco_io = (uint16_t)(g_tco_base & 0xFFE0U);
            bool base_en = ((g_tco_ctl & (1U << 8)) != 0);
            if (base_en && tco_io != 0) {
                g_tco1_cnt = inw((uint16_t)(tco_io + 0x08U));
                g_tco_locked = ((g_tco1_cnt & 1U) != 0);
            }
            con_printf("SMBus %02x:%02x.%x TCOBASE=0x%x TCO1_CNT=0x%04x [LOCK=%u]\n",
                       bus, dev, func, g_tco_base, g_tco1_cnt, g_tco_locked ? 1U : 0U);
        }
    }

    g_bs->FreePool(handles);
}

static void scan_acpi_fadt(void) {
    g_acpi_reset_ok = false;
    memset(&g_acpi_reset_reg, 0, sizeof(g_acpi_reset_reg));
    g_acpi_reset_val = 0;

    con_puts("\n=== [3] ACPI FADT Reset ===\n");
    ACPI_RSDP_V2 *rsdp = NULL;
    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        if (efi_guid_eq(&g_st->ConfigurationTable[i].VendorGuid, &g_acpi20_guid)) {
            rsdp = (ACPI_RSDP_V2 *)g_st->ConfigurationTable[i].VendorTable;
            break;
        }
    }
    if (!rsdp || memcmp(rsdp->Signature, "RSD PTR ", 8) != 0 || rsdp->XsdtAddress == 0) {
        con_puts("ACPI 2.0 RSDP/XSDT not found.\n");
        return;
    }

    ACPI_SDT_HEADER *xsdt = (ACPI_SDT_HEADER *)(uintptr_t)rsdp->XsdtAddress;
    if (memcmp(xsdt->Signature, "XSDT", 4) != 0 || xsdt->Length < sizeof(ACPI_SDT_HEADER)) {
        con_puts("Invalid XSDT.\n");
        return;
    }

    uint32_t entries = (xsdt->Length - (uint32_t)sizeof(ACPI_SDT_HEADER)) / 8U;
    uint64_t *ptrs = (uint64_t *)((uint8_t *)xsdt + sizeof(ACPI_SDT_HEADER));
    for (uint32_t i = 0; i < entries; i++) {
        ACPI_SDT_HEADER *hdr = (ACPI_SDT_HEADER *)(uintptr_t)ptrs[i];
        if (!hdr || memcmp(hdr->Signature, "FACP", 4) != 0) continue;
        if (hdr->Length < 129U) return;
        ACPI_FADT *fadt = (ACPI_FADT *)hdr;
        bool sup = ((fadt->Flags & ACPI_FADT_RESET_REG_SUP) != 0);
        g_acpi_reset_ok = sup;
        g_acpi_reset_reg = fadt->ResetReg;
        g_acpi_reset_val = fadt->ResetValue;
        con_printf("FADT rev=%u SUP=%u space=%u addr=0x%lx val=0x%02x\n",
                   hdr->Revision, sup ? 1U : 0U,
                   fadt->ResetReg.AddressSpaceId, fadt->ResetReg.Address, fadt->ResetValue);
        return;
    }
}

static void scan_xdci_and_vars(void) {
    con_puts("\n=== [4] xDCI (USB 2.0 Device) & Dual-Role + Setup Vars ===\n");

    /* Scan EFI_PCI_IO_PROTOCOL for USB Device Controller (0x0C / 0x03 / 0xFE). */
    UINTN handle_count = 0;
    EFI_HANDLE *handles = NULL;
    uint32_t xdci_found = 0;
    if (g_bs->LocateHandleBuffer(ByProtocol, &g_pci_guid, NULL, &handle_count, &handles) == EFI_SUCCESS && handles) {
        for (UINTN i = 0; i < handle_count; i++) {
            EFI_PCI_IO_PROTOCOL *pci = NULL;
            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_pci_guid, (VOID **)&pci)) || !pci) continue;
            UINTN seg = 0, bus = 0, dev = 0, func = 0;
            pci->GetLocation(pci, &seg, &bus, &dev, &func);
            uint32_t id = 0, cr = 0;
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x00, 1, &id);
            pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x08, 1, &cr);
            if (((cr >> 24) & 0xFFU) == 0x0CU && ((cr >> 16) & 0xFFU) == 0x03U && ((cr >> 8) & 0xFFU) == 0xFEU) {
                xdci_found++;
                uint16_t cmd = 0;
                uint32_t bar0_lo = 0, bar0_hi = 0;
                pci->Pci.Read(pci, EfiPciIoWidthUint16, 0x04, 1, &cmd);
                pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x10, 1, &bar0_lo);
                uint64_t bar0 = (uint64_t)(bar0_lo & ~0xFU);
                if ((bar0_lo & 0x6U) == 0x4U) {
                    pci->Pci.Read(pci, EfiPciIoWidthUint32, 0x14, 1, &bar0_hi);
                    bar0 |= ((uint64_t)bar0_hi << 32);
                }
                uint32_t gsnpsid = 0, gctl = 0;
                if (bar0 != 0) {
                    if ((cmd & 0x2U) == 0) {
                        pci->Attributes(pci, EfiPciIoAttributeOperationEnable,
                                        EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL);
                    }
                    gsnpsid = *(volatile uint32_t *)(uintptr_t)(bar0 + 0xC120ULL);
                    gctl = *(volatile uint32_t *)(uintptr_t)(bar0 + 0xC110ULL);
                }
                con_printf("[xDCI FOUND] %02x:%02x.%x %04x:%04x CMD=0x%04x BAR0=0x%lx GSNPSID=0x%08x GCTL=0x%08x\n",
                           bus, dev, func, id & 0xFFFFU, id >> 16, cmd, bar0, gsnpsid, gctl);
            }
        }
        g_bs->FreePool(handles);
    }
    if (!xdci_found) {
        con_puts("No class 0C:03:FE xDCI controller in PciIo handles.\n");
    }

    /* Raw legacy PCI CF8/CFC probe for TCSS 00:0D.1 and PCH 80:14.1 */
    uint32_t tcss_id = pci_cfg_read32(0x00, 0x0D, 0x01, 0x00);
    uint32_t tcss_cr = pci_cfg_read32(0x00, 0x0D, 0x01, 0x08);
    uint32_t pch_id  = pci_cfg_read32(0x80, 0x14, 0x01, 0x00);
    uint32_t pch_cr  = pci_cfg_read32(0x80, 0x14, 0x01, 0x08);
    con_printf("Raw PCI 00:0d.1: ID=0x%08x CR=0x%08x  |  80:14.1: ID=0x%08x CR=0x%08x\n",
               tcss_id, tcss_cr, pch_id, pch_cr);

    /* Dual-role capability 0xC0 registers on TXHC / XHCI */
    for (uint32_t i = 0; i < g_xhci_count; i++) {
        XHCI_CONTROLLER_INFO *x = &g_xhci[i];
        uint32_t cap_off = 0;
        for (uint8_t c = 0; c < x->ext_cap_count; c++) {
            if (x->ext_cap_ids[c] == 0xC0U) {
                cap_off = x->ext_cap_offsets[c];
                break;
            }
        }
        if (cap_off != 0 && cap_off <= 0xFF90U && x->bar0 != 0) {
            uint32_t cfg0 = *(volatile uint32_t *)(uintptr_t)(x->bar0 + cap_off + 0x68U);
            uint32_t cfg1 = *(volatile uint32_t *)(uintptr_t)(x->bar0 + cap_off + 0x6CU);
            con_printf("DRD %02x:%02x.%x cap=0x%x CFG0(0x%x)=0x%08x [ID_EN=%u ID=%u VBUS=%u] CFG1=0x%08x [HOST=%u]\n",
                       x->bus, x->dev, x->func, cap_off, cap_off + 0x68U, cfg0,
                       (unsigned)((cfg0 >> 21) & 1U),
                       (unsigned)((cfg0 >> 20) & 1U),
                       (unsigned)((cfg0 >> 24) & 1U),
                       cfg1,
                       (unsigned)((cfg1 >> 29) & 1U));
        }
    }

    /* Read-only NVRAM variable walk (matching setup/pch/tcss/xdci/usb/sa/cpu/lenovo) */
    EFI_RUNTIME_SERVICES *rt = g_st ? g_st->RuntimeServices : NULL;
    if (!rt || !rt->GetNextVariableName || !rt->GetVariable) {
        con_puts("RuntimeServices variable API unavailable.\n");
        return;
    }

    con_puts("Matching NVRAM vars:\n");
    CHAR16 name_buf[256];
    EFI_GUID guid;
    memset(name_buf, 0, sizeof(name_buf));
    memset(&guid, 0, sizeof(guid));
    uint32_t total = 0, shown = 0;
    for (int iter = 0; iter < 512; iter++) {
        UINTN name_sz = sizeof(name_buf);
        EFI_STATUS st = rt->GetNextVariableName(&name_sz, name_buf, &guid);
        if (st == EFI_NOT_FOUND) break;
        if (EFI_ERROR(st)) break;
        total++;

        char ascii[128];
        char16_to_ascii(name_buf, ascii, sizeof(ascii));
        if (is_interesting_var(ascii)) {
            UINTN dsz = 0;
            UINT32 attr = 0;
            rt->GetVariable(name_buf, &guid, &attr, &dsz, NULL);
            if (shown < 16) {
                char gstr[40];
                fmt_guid(&guid, gstr, sizeof(gstr));
                con_printf("  %s  sz=%u attr=0x%x guid=%s\n", ascii, (unsigned)dsz, attr, gstr);
            }
            shown++;
        }
    }
    con_printf("Total NVRAM vars scanned: %u (matched: %u)\n", total, shown);

    /* Live xDCI NVRAM switch bytes (read-only) */
    {
        static uint8_t vbuf[8192];
        UINTN sz = SA_SETUP_SIZE;
        UINT32 attr = 0;
        uint8_t sa_xhci = 0xFF, sa_xdci = 0xFF, pch_xdci = 0xFF, drs_dis = 0xFF;
        if (rt->GetVariable(u"SaSetup", &g_sa_setup_guid, &attr, &sz, vbuf) == EFI_SUCCESS && sz == SA_SETUP_SIZE) {
            sa_xhci = vbuf[SA_TCSS_XHCI_OFF];
            sa_xdci = vbuf[SA_TCSS_XDCI_OFF];
        }
        sz = PCH_SETUP_SIZE;
        if (rt->GetVariable(u"PchSetup", &g_pch_setup_guid, &attr, &sz, vbuf) == EFI_SUCCESS && sz == PCH_SETUP_SIZE) {
            pch_xdci = vbuf[PCH_XDCI_OFF];
        }
        sz = SETUP_SIZE;
        if (rt->GetVariable(u"Setup", &g_setup_guid, &attr, &sz, vbuf) == EFI_SUCCESS && sz == SETUP_SIZE) {
            drs_dis = vbuf[SETUP_USBC_DRS_DIS];
        }
        con_printf("NVRAM xDCI: SaSetup[0xB6/B7]=%u/%u  PchSetup[0x59]=%u  Setup[0xB12 drs_dis]=%u\n",
                   sa_xhci, sa_xdci, pch_xdci, drs_dis);
    }
}

static EFI_STATUS toggle_one_var(const char *label, CHAR16 *wname, EFI_GUID *guid,
                                 UINTN expected_size, UINTN offset, uint8_t new_val,
                                 bool check_sa_xhci) {
    EFI_RUNTIME_SERVICES *rt = g_st ? g_st->RuntimeServices : NULL;
    if (!rt || !rt->GetVariable || !rt->SetVariable) {
        return EFI_UNSUPPORTED;
    }
    static uint8_t buf[8192];
    if (expected_size > sizeof(buf) || offset >= expected_size) {
        return EFI_INVALID_PARAMETER;
    }
    UINTN sz = sizeof(buf);
    UINT32 attr = 0;
    EFI_STATUS st = rt->GetVariable(wname, guid, &attr, &sz, buf);
    if (EFI_ERROR(st)) {
        con_printf("  [ERR] %s GetVariable failed: 0x%016lx\n", label, st);
        return st;
    }
    if (sz != expected_size) {
        con_printf("  [ABORT] %s size mismatch: got=%u expected=%u\n",
                   label, (unsigned)sz, (unsigned)expected_size);
        return EFI_INVALID_PARAMETER;
    }
    if (check_sa_xhci && buf[SA_TCSS_XHCI_OFF] != 1U) {
        con_printf("  [ABORT] %s sanity check failed: [0xB6]=%u (expected 1)\n",
                   label, buf[SA_TCSS_XHCI_OFF]);
        return EFI_INVALID_PARAMETER;
    }
    uint8_t old_val = buf[offset];
    if (old_val == new_val) {
        con_printf("  [OK] %s[0x%x] already %u\n", label, (unsigned)offset, new_val);
        return EFI_SUCCESS;
    }
    buf[offset] = new_val;
    st = rt->SetVariable(wname, guid, attr, sz, buf);
    if (EFI_ERROR(st)) {
        con_printf("  [ERR] %s[0x%x] SetVariable(%u->%u) failed: 0x%016lx\n",
                   label, (unsigned)offset, old_val, new_val, st);
        return st;
    }
    UINTN rsz = sizeof(buf);
    UINT32 rattr = 0;
    EFI_STATUS rst = rt->GetVariable(wname, guid, &rattr, &rsz, buf);
    if (EFI_ERROR(rst) || rsz != expected_size || buf[offset] != new_val) {
        con_printf("  [WARN] %s[0x%x] readback mismatch (st=0x%016lx val=%u)\n",
                   label, (unsigned)offset, rst, buf[offset]);
        return EFI_DEVICE_ERROR;
    }
    con_printf("  [OK] %s[0x%x]: %u -> %u (verified)\n", label, (unsigned)offset, old_val, new_val);
    return EFI_SUCCESS;
}

static void apply_xdci_nvram_toggle(bool enable) {
    con_printf("\n--- %s xDCI in BIOS NVRAM ---\n", enable ? "Enabling" : "Restoring default");
    EFI_STATUS s1 = toggle_one_var("SaSetup",  u"SaSetup",  &g_sa_setup_guid,
                                   SA_SETUP_SIZE,  SA_TCSS_XDCI_OFF,  enable ? 1U : 0U, true);
    EFI_STATUS s2 = toggle_one_var("PchSetup", u"PchSetup", &g_pch_setup_guid,
                                   PCH_SETUP_SIZE, PCH_XDCI_OFF,      enable ? 1U : 0U, false);
    EFI_STATUS s3 = toggle_one_var("Setup",    u"Setup",    &g_setup_guid,
                                   SETUP_SIZE,     SETUP_USBC_DRS_DIS, enable ? 0U : 1U, false);
    if (!EFI_ERROR(s1) && !EFI_ERROR(s2) && !EFI_ERROR(s3)) {
        con_puts("All 3 xDCI NVRAM flags updated! Press [B] to reboot and check [4].\n");
    } else {
        con_puts("One or more SetVariable calls failed (BIOS may write-protect Setup vars).\n");
    }
}

static EFI_STATUS write_file_chunked(EFI_FILE_PROTOCOL *dir, const char *filename,
                                     const void *data, UINTN size) {
    CHAR16 wname[128];
    ascii_to_char16(filename, wname, sizeof(wname));

    EFI_FILE_PROTOCOL *old = NULL;
    if (dir->Open(dir, &old, wname, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS && old) {
        old->Delete(old); /* UEFI Delete() always closes handle */
    }

    EFI_FILE_PROTOCOL *f = NULL;
    EFI_STATUS st = dir->Open(dir, &f, wname,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (EFI_ERROR(st) || !f) {
        return st;
    }

    const uint8_t *p = (const uint8_t *)data;
    UINTN rem = size;
    while (rem > 0) {
        UINTN chunk = (rem > 65536U) ? 65536U : rem;
        UINTN wr = chunk;
        st = f->Write(f, &wr, (VOID *)p);
        if (EFI_ERROR(st) || wr == 0) break;
        p += wr;
        rem -= wr;
    }
    f->Flush(f);
    f->Close(f);
    return (rem == 0) ? EFI_SUCCESS : (EFI_ERROR(st) ? st : EFI_DEVICE_ERROR);
}

static EFI_STATUS open_target_volume(EFI_FILE_PROTOCOL **root_out, EFI_FILE_PROTOCOL **dir_out) {
    *root_out = NULL;
    *dir_out = NULL;

    UINTN count = 0;
    EFI_HANDLE *handles = NULL;
    EFI_STATUS st = g_bs->LocateHandleBuffer(ByProtocol, &g_sfs_guid, NULL, &count, &handles);
    if (EFI_ERROR(st) || !handles || count == 0) {
        con_printf("LocateHandleBuffer(SFS) failed: 0x%016lx\n", st);
        return st ? st : EFI_NOT_FOUND;
    }

    CHAR16 probe_marker[] = u"EFI\\OC\\Tools\\OcHvProbe.efi";
    CHAR16 dir_name[] = u"ochv_dump";

    /* Pass 1: ONLY target the USB volume containing \EFI\OC\Tools\OcHvProbe.efi (never internal EFI). */
    for (UINTN i = 0; i < count; i++) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
        EFI_FILE_PROTOCOL *root = NULL;
        EFI_FILE_PROTOCOL *test = NULL;
        if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_sfs_guid, (VOID **)&sfs)) || !sfs) continue;
        if (EFI_ERROR(sfs->OpenVolume(sfs, &root)) || !root) continue;
        if (root->Open(root, &test, probe_marker, EFI_FILE_MODE_READ, 0) == EFI_SUCCESS && test) {
            test->Close(test);
            EFI_FILE_PROTOCOL *dir = NULL;
            EFI_STATUS dst = root->Open(root, &dir, dir_name,
                                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                                        EFI_FILE_DIRECTORY);
            if (!EFI_ERROR(dst) && dir) {
                con_printf("Target SFS[%u] (\\EFI\\OC\\Tools\\OcHvProbe.efi found)\n", (unsigned)i);
                *root_out = root;
                *dir_out = dir;
                g_bs->FreePool(handles);
                return EFI_SUCCESS;
            }
            con_printf("SFS[%u] matched USB but mkdir failed: 0x%016lx\n", (unsigned)i, dst);
        }
        root->Close(root);
    }

    /* Pass 2: fallback to LoadedImage->DeviceHandle only if explicitly provided. */
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    if (!EFI_ERROR(g_bs->HandleProtocol(g_image_handle, &g_loaded_img_guid, (VOID **)&li)) &&
        li && li->DeviceHandle) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
        EFI_FILE_PROTOCOL *root = NULL;
        EFI_FILE_PROTOCOL *dir = NULL;
        if (!EFI_ERROR(g_bs->HandleProtocol(li->DeviceHandle, &g_sfs_guid, (VOID **)&sfs)) && sfs &&
            !EFI_ERROR(sfs->OpenVolume(sfs, &root)) && root) {
            EFI_STATUS dst = root->Open(root, &dir, dir_name,
                                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                                        EFI_FILE_DIRECTORY);
            if (!EFI_ERROR(dst) && dir) {
                con_puts("Target: LoadedImage->DeviceHandle\n");
                *root_out = root;
                *dir_out = dir;
                g_bs->FreePool(handles);
                return EFI_SUCCESS;
            }
            root->Close(root);
        }
    }

    con_puts("USB volume containing \\EFI\\OC\\Tools\\OcHvProbe.efi not found.\n");
    g_bs->FreePool(handles);
    return EFI_NOT_FOUND;
}

static void export_hii_and_vars(void) {
    con_puts("\n--- Exporting HII & NVRAM (read-only to BIOS) ---\n");
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_FILE_PROTOCOL *dir = NULL;
    EFI_STATUS st = open_target_volume(&root, &dir);
    if (EFI_ERROR(st) || !root || !dir) {
        return;
    }

    /* 1. Export vars.txt + var_<name>.bin for Setup-related variables */
    EFI_RUNTIME_SERVICES *rt = g_st->RuntimeServices;
    char *vars_txt = NULL;
    UINTN vars_cap = 65536U;
    int vars_pos = 0;
    if (g_bs->AllocatePool(EfiBootServicesData, vars_cap, (VOID **)&vars_txt) == EFI_SUCCESS && vars_txt) {
        vars_txt[0] = '\0';
        CHAR16 name_buf[256];
        EFI_GUID guid;
        memset(name_buf, 0, sizeof(name_buf));
        memset(&guid, 0, sizeof(guid));

        uint32_t var_count = 0, blob_count = 0;
        for (int iter = 0; iter < 512; iter++) {
            UINTN name_sz = sizeof(name_buf);
            st = rt->GetNextVariableName(&name_sz, name_buf, &guid);
            if (EFI_ERROR(st)) break;
            var_count++;

            char ascii[128];
            char gstr[40];
            char16_to_ascii(name_buf, ascii, sizeof(ascii));
            fmt_guid(&guid, gstr, sizeof(gstr));

            UINTN dsz = 0;
            UINT32 attr = 0;
            rt->GetVariable(name_buf, &guid, &attr, &dsz, NULL);

            if ((UINTN)vars_pos + 256U < vars_cap) {
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, ascii);
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, "\t");
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, gstr);
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, "\t");
                vars_pos += fmt_dec(vars_txt + vars_pos, vars_cap - (size_t)vars_pos - 1, dsz);
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, "\t0x");
                vars_pos += fmt_hex(vars_txt + vars_pos, vars_cap - (size_t)vars_pos - 1, attr, 8, false);
                vars_pos = append_str(vars_txt, vars_cap, vars_pos, "\n");
            }

            if (is_dump_var(ascii) && dsz > 0 && dsz <= 65536U) {
                void *blob = NULL;
                if (g_bs->AllocatePool(EfiBootServicesData, dsz, &blob) == EFI_SUCCESS && blob) {
                    UINTN read_sz = dsz;
                    if (rt->GetVariable(name_buf, &guid, &attr, &read_sz, blob) == EFI_SUCCESS) {
                        char fname[128];
                        int fp = 0;
                        fp = append_str(fname, sizeof(fname), fp, "var_");
                        for (int k = 0; ascii[k] && fp < 118; k++) {
                            char ch = ascii[k];
                            bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                      (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
                            fname[fp++] = ok ? ch : '_';
                        }
                        fname[fp] = '\0';
                        append_str(fname, sizeof(fname), fp, ".bin");
                        if (write_file_chunked(dir, fname, blob, read_sz) == EFI_SUCCESS) {
                            blob_count++;
                        }
                    }
                    g_bs->FreePool(blob);
                }
            }
        }
        write_file_chunked(dir, "vars.txt", vars_txt, (UINTN)vars_pos);
        g_bs->FreePool(vars_txt);
        con_printf("Wrote \\ochv_dump\\vars.txt (%u vars, %u bytes) and %u var_*.bin blobs.\n",
                   var_count, (unsigned)vars_pos, blob_count);
    }

    /* 2. Export HII Database */
    EFI_HII_DATABASE_PROTOCOL *hii = NULL;
    st = g_bs->LocateProtocol(&g_hii_guid, NULL, (VOID **)&hii);
    if (EFI_ERROR(st) || !hii || !hii->ExportPackageLists) {
        con_printf("LocateProtocol(HiiDatabase) failed: 0x%016lx\n", st);
    } else {
        UINTN hii_sz = 0;
        st = hii->ExportPackageLists(hii, NULL, &hii_sz, NULL);
        if (st == EFI_BUFFER_TOO_SMALL && hii_sz > 0) {
            void *hii_buf = NULL;
            if (g_bs->AllocatePool(EfiBootServicesData, hii_sz, &hii_buf) == EFI_SUCCESS && hii_buf) {
                st = hii->ExportPackageLists(hii, NULL, &hii_sz, hii_buf);
                if (st == EFI_SUCCESS) {
                    EFI_STATUS ws = write_file_chunked(dir, "hii.bin", hii_buf, hii_sz);
                    if (ws == EFI_SUCCESS) {
                        con_printf("Wrote \\ochv_dump\\hii.bin (%u bytes).\n", (unsigned)hii_sz);
                    } else {
                        con_printf("Write hii.bin failed: 0x%016lx\n", ws);
                    }
                } else {
                    con_printf("ExportPackageLists failed: 0x%016lx\n", st);
                }
                g_bs->FreePool(hii_buf);
            }
        } else {
            con_printf("ExportPackageLists(size) returned: 0x%016lx (sz=%u)\n", st, (unsigned)hii_sz);
        }
    }

    dir->Flush(dir);
    dir->Close(dir);
    root->Close(root);
    con_puts("Export done. Reboot back to macOS and run tools/parse_hii_xdci.py.\n");
}

static uint32_t build_info_flags(void) {
    uint32_t f = 0;
    if (g_vmx_mismatch) f |= OCHV_INFO_VMX_MISMATCH;
    for (uint32_t i = 0; i < g_xhci_count; i++) {
        if (g_xhci[i].has_dbc) {
            if (g_xhci[i].bus == 0x00 && g_xhci[i].dev == 0x0D) f |= OCHV_INFO_TXHC_HAS_DBC;
            if (g_xhci[i].bus == 0x80 && g_xhci[i].dev == 0x14) f |= OCHV_INFO_PCH_HAS_DBC;
        }
    }
    if (g_tco_found) f |= OCHV_INFO_TCO_FOUND;
    if (g_tco_locked) f |= OCHV_INFO_TCO_LOCKED;
    if (g_acpi_reset_ok) f |= OCHV_INFO_ACPI_RESET_OK;
    return f;
}

static void send_rsp(XHCI_DBC_STATE *dbc, uint8_t rsp_cmd, uint16_t seq,
                     const void *payload, uint32_t plen) {
    uint8_t tx[DBC_BUF_SIZE];
    if (sizeof(OCHV_MSG_HDR) + plen > sizeof(tx)) return;
    OCHV_MSG_HDR hdr;
    hdr.magic = OCHV_MAGIC;
    hdr.version = OCHV_PROTO_VER;
    hdr.cmd = rsp_cmd;
    hdr.seq = seq;
    hdr.payload_len = plen;
    memcpy(tx, &hdr, sizeof(hdr));
    if (payload && plen > 0) memcpy(tx + sizeof(hdr), payload, plen);
    xhci_dbc_send(dbc, tx, (uint32_t)sizeof(hdr) + plen);
}

static void handle_dbc_frame(XHCI_DBC_STATE *dbc, const uint8_t *rx, uint32_t len) {
    if (len < sizeof(OCHV_MSG_HDR)) return;
    OCHV_MSG_HDR hdr;
    memcpy(&hdr, rx, sizeof(hdr));
    if (hdr.magic != OCHV_MAGIC) {
        OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_BAD_MAGIC, 0 };
        send_rsp(dbc, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
        return;
    }
    if (hdr.version != OCHV_PROTO_VER) {
        OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_BAD_VER, 0 };
        send_rsp(dbc, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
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
            pong.mode = OCHV_MODE_PROBE;
            pong.dbc_port = (uint8_t)((dbc->last_dcst & DBC_ST_PORT_MASK) >> DBC_ST_PORT_SHIFT);
            pong.core_count = (uint16_t)g_cpu_count;
            pong.flags = build_info_flags();
            pong.uptime_tsc = rdtsc();
            pong.echo_nonce = nonce;
            send_rsp(dbc, OCHV_RSP_PONG, hdr.seq, &pong, sizeof(pong));
            break;
        }
        case OCHV_CMD_GET_INFO: {
            OCHV_INFO_PAYLOAD info;
            memset(&info, 0, sizeof(info));
            info.mode = OCHV_MODE_PROBE;
            info.p_core_count = (uint8_t)g_p_cores;
            info.e_core_count = (uint8_t)g_e_cores;
            info.total_cores = (uint8_t)g_cpu_count;
            info.flags = build_info_flags();
            info.bsp_feature_control = g_cpus[0].feature_control;
            info.bsp_vmx_basic = g_cpus[0].vmx_msrs[0];
            info.bsp_vmx_ept_vpid = g_cpus[0].vmx_msrs[12];
            info.bsp_vmx_procbased2 = g_cpus[0].vmx_msrs[11];
            info.bsp_vmx_misc = g_cpus[0].vmx_msrs[5];
            for (uint32_t i = 0; i < g_xhci_count; i++) {
                if (g_xhci[i].bus == 0x00 && g_xhci[i].dev == 0x0D) info.txhc_dbc_offset = g_xhci[i].dbc_offset;
                if (g_xhci[i].bus == 0x80 && g_xhci[i].dev == 0x14) info.pch_dbc_offset = g_xhci[i].dbc_offset;
            }
            info.tco_base = g_tco_base;
            info.tco1_cnt = g_tco1_cnt;
            info.acpi_reset_addr = g_acpi_reset_reg.Address;
            info.acpi_reset_space = g_acpi_reset_reg.AddressSpaceId;
            info.acpi_reset_val = g_acpi_reset_val;
            send_rsp(dbc, OCHV_RSP_INFO, hdr.seq, &info, sizeof(info));
            break;
        }
        case OCHV_CMD_REBOOT_WARM:
        case OCHV_CMD_REBOOT_COLD:
        case OCHV_CMD_REBOOT_ACPI: {
            OCHV_ACK_PAYLOAD ack = { hdr.cmd, 0, 0 };
            send_rsp(dbc, OCHV_RSP_ACK, hdr.seq, &ack, sizeof(ack));
            g_bs->Stall(50000);
            if (hdr.cmd == OCHV_CMD_REBOOT_ACPI && g_acpi_reset_ok) hw_reset_acpi(&g_acpi_reset_reg, g_acpi_reset_val);
            else hw_reset_cf9(hdr.cmd == OCHV_CMD_REBOOT_COLD);
            break;
        }
        default: {
            OCHV_ACK_PAYLOAD err = { hdr.cmd, OCHV_ERR_UNKNOWN_CMD, 0 };
            send_rsp(dbc, OCHV_RSP_ERR, hdr.seq, &err, sizeof(err));
            break;
        }
    }
}

static void run_dbc_server(uint32_t idx) {
    if (idx >= g_xhci_count || !g_xhci[idx].has_dbc) {
        con_puts("Selected controller has no DbC capability.\n");
        return;
    }
    XHCI_CONTROLLER_INFO *x = &g_xhci[idx];
    EFI_PCI_IO_PROTOCOL *pci = g_xhci_pci[idx];
    pci->Attributes(pci, EfiPciIoAttributeOperationEnable,
                    EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_BUS_MASTER, NULL);

    EFI_PHYSICAL_ADDRESS dma_pa = 0xFFFFFFFFULL;
    UINTN dma_pages = DBC_DMA_MIN_BYTES / 4096U;
    if (EFI_ERROR(g_bs->AllocatePages(AllocateMaxAddress, EfiBootServicesData, dma_pages, &dma_pa))) {
        con_puts("AllocatePages(<4GB) failed.\n");
        return;
    }
    XHCI_DBC_STATE dbc;
    if (xhci_dbc_init(&dbc, x->bar0, x->dbc_offset,
                      (void *)(uintptr_t)dma_pa, (uint64_t)dma_pa, DBC_DMA_MIN_BYTES) != 0) {
        g_bs->FreePages(dma_pa, dma_pages);
        return;
    }
    con_printf("Live DbC on %02x:%02x.%x off=0x%x. Press [ESC] to stop.\n",
               x->bus, x->dev, x->func, x->dbc_offset);
    uint8_t rx_buf[DBC_BUF_SIZE];
    for (;;) {
        uint32_t rx_len = 0;
        uint32_t ev = xhci_dbc_poll(&dbc, rx_buf, sizeof(rx_buf), &rx_len);
        if (ev & DBC_POLL_STATE_CHANGED) {
            con_printf("[DbC] DCCTRL=0x%08x DCST=0x%08x DCPORTSC=0x%08x\n",
                       dbc.last_dcctrl, dbc.last_dcst, dbc.last_dcportsc);
        }
        if ((ev & DBC_POLL_RX_DATA) && rx_len > 0) handle_dbc_frame(&dbc, rx_buf, rx_len);
        EFI_INPUT_KEY key;
        if (con_try_read_key(&key) && key.ScanCode == SCAN_ESC) break;
        g_bs->Stall(1000);
    }
    xhci_dbc_stop(&dbc);
    g_bs->FreePages(dma_pa, dma_pages);
}

static void print_menu(void) {
    con_puts("\n=== Actions ===\n");
    con_puts("  [X] ENABLE xDCI (SaSetup[0xB7]=1, PchSetup[0x59]=1, Setup[0xB12]=0)\n");
    con_puts("  [U] UNDO / Restore xDCI defaults (0, 0, 1)\n");
    con_puts("  [B] Reboot now (apply NVRAM changes)\n");
    con_puts("  [E] Export HII & NVRAM to USB \\ochv_dump\\ (read-only)\n");
    con_puts("  [D] Start DbC Server on TXHC (USB 3.x only)\n");
    con_puts("  [R] Re-scan hardware\n");
    con_puts("  [Q]/[ESC] Exit to OpenCore\n> ");
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    g_image_handle = ImageHandle;
    g_st = SystemTable;
    g_bs = SystemTable->BootServices;

    if (g_bs && g_bs->SetWatchdogTimer) {
        g_bs->SetWatchdogTimer(0, 0, 0, NULL);
    }

    con_init(SystemTable);
    con_clear();

    char vendor[64];
    char16_to_ascii(SystemTable->FirmwareVendor, vendor, sizeof(vendor));
    con_printf("OC-HV Probe (U1 xDCI + HII) | FW=%s rev=0x%x\n",
               vendor, SystemTable->FirmwareRevision);
    con_puts("------------------------------------------------------------\n");

    scan_cpus();
    scan_pci_devices();
    scan_acpi_fadt();
    scan_xdci_and_vars();

    for (;;) {
        print_menu();
        EFI_INPUT_KEY key;
        con_wait_key(&key);
        if (key.ScanCode == SCAN_ESC || key.UnicodeChar == 'q' || key.UnicodeChar == 'Q') {
            con_puts("exit\n");
            break;
        }
        if (key.UnicodeChar == 'x' || key.UnicodeChar == 'X') {
            con_puts("X\n");
            apply_xdci_nvram_toggle(true);
        } else if (key.UnicodeChar == 'u' || key.UnicodeChar == 'U') {
            con_puts("U\n");
            apply_xdci_nvram_toggle(false);
        } else if (key.UnicodeChar == 'b' || key.UnicodeChar == 'B') {
            con_puts("Rebooting...\n");
            g_bs->Stall(200000);
            if (g_acpi_reset_ok) hw_reset_acpi(&g_acpi_reset_reg, g_acpi_reset_val);
            else hw_reset_cf9(true);
        } else if (key.UnicodeChar == 'e' || key.UnicodeChar == 'E') {
            con_puts("E\n");
            export_hii_and_vars();
        } else if (key.UnicodeChar == 'r' || key.UnicodeChar == 'R') {
            con_puts("rescan\n");
            scan_cpus();
            scan_pci_devices();
            scan_acpi_fadt();
            scan_xdci_and_vars();
        } else if (key.UnicodeChar == 'd' || key.UnicodeChar == 'D') {
            con_puts("D\n");
            int pick = -1;
            for (uint32_t i = 0; i < g_xhci_count; i++) {
                if (g_xhci[i].has_dbc && g_xhci[i].bus == 0x00 && g_xhci[i].dev == 0x0D) {
                    pick = (int)i;
                    break;
                }
            }
            if (pick >= 0) run_dbc_server((uint32_t)pick);
            else con_puts("No TXHC DbC found.\n");
        } else if (key.UnicodeChar >= '0' && key.UnicodeChar <= '9') {
            con_printf("%u\n", (unsigned)(key.UnicodeChar - '0'));
            run_dbc_server((uint32_t)(key.UnicodeChar - '0'));
        } else {
            con_puts("\n");
        }
    }

    return EFI_SUCCESS;
}
