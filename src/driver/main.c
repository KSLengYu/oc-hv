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
static EFI_GUID g_loaded_img_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID g_ochv_nvram_guid = OCHV_NVRAM_GUID;
static EFI_GUID g_text_in_ex_guid = EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID;
static EFI_GUID g_gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static EFI_GUID g_sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;

static EFI_SYSTEM_TABLE *g_st = NULL;
static EFI_BOOT_SERVICES *g_bs = NULL;
static EFI_PCI_IO_PROTOCOL *g_txhc_pci = NULL;

static HV_GLOBAL *g_hv = NULL;
static uint64_t g_hv_pa = 0;
static uint64_t g_hv_bytes = 0;

static EFI_IMAGE_LOAD          g_orig_load_image = NULL;
static EFI_IMAGE_START         g_orig_start_image = NULL;
static EFI_EXIT_BOOT_SERVICES  g_orig_exit_boot_services = NULL;

static uint8_t g_bypass_requested = 0;
static uint8_t g_hv_activated = 0;
static uint8_t g_dbc_requested = 0;
static uint8_t g_inject_fallback_args = 0;
static char    g_fallback_args[128];

static EFI_GUID g_apple_boot_guid = {
    0x7C436110, 0xAB2A, 0x4BBB,
    { 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82 }
};

static bool char16_icontains(const CHAR16 *hay, UINTN hay_chars, const char *needle) {
    UINTN nlen = 0;
    while (needle[nlen]) nlen++;
    if (nlen == 0 || hay_chars < nlen) return false;
    for (UINTN i = 0; i + nlen <= hay_chars; i++) {
        bool match = true;
        for (UINTN j = 0; j < nlen; j++) {
            CHAR16 ch = hay[i + j];
            if (ch >= 'A' && ch <= 'Z') ch = (CHAR16)(ch + ('a' - 'A'));
            char nc = needle[j];
            if (nc >= 'A' && nc <= 'Z') nc = (char)(nc + ('a' - 'A'));
            if (ch != (CHAR16)(uint8_t)nc) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static bool char16_matches_filename(const CHAR16 *hay, UINTN hay_chars, const char *name) {
    UINTN nlen = 0;
    while (name[nlen]) nlen++;
    if (nlen == 0 || hay_chars < nlen) return false;
    UINTN end = hay_chars;
    while (end > 0 && hay[end - 1] == 0) end--;
    if (end < nlen) return false;
    UINTN start = end - nlen;
    if (start > 0 && hay[start - 1] != '\\' && hay[start - 1] != '/') {
        return false;
    }
    for (UINTN j = 0; j < nlen; j++) {
        CHAR16 ch = hay[start + j];
        if (ch >= 'A' && ch <= 'Z') ch = (CHAR16)(ch + ('a' - 'A'));
        char nc = name[j];
        if (nc >= 'A' && nc <= 'Z') nc = (char)(nc + ('a' - 'A'));
        if (ch != (CHAR16)(uint8_t)nc) return false;
    }
    return true;
}

static uint8_t classify_device_path(EFI_DEVICE_PATH_PROTOCOL *dp) {
    if (!dp) return HV_OS_UNKNOWN;
    EFI_DEVICE_PATH_PROTOCOL *cur = dp;
    for (int guard = 0; guard < 64; guard++) {
        if (cur->Type == 0x7FU) break; /* End of Hardware Device Path */
        UINTN len = (UINTN)cur->Length[0] | ((UINTN)cur->Length[1] << 8);
        if (len < 4U) break;
        if (cur->Type == 0x04U && cur->SubType == 0x04U && len > 4U) {
            /* Media Device Path -> File Path Node (UTF-16 string) */
            const CHAR16 *path_str = (const CHAR16 *)((const uint8_t *)cur + 4);
            UINTN chars = (len - 4U) / 2U;
            if (char16_matches_filename(path_str, chars, "bootmgfw.efi") ||
                char16_icontains(path_str, chars, "microsoft")) {
                return HV_OS_WINDOWS;
            }
            if (char16_matches_filename(path_str, chars, "boot.efi") ||
                char16_icontains(path_str, chars, "\\coreservices\\")) {
                return HV_OS_MACOS;
            }
        }
        cur = (EFI_DEVICE_PATH_PROTOCOL *)((uint8_t *)cur + len);
    }
    return HV_OS_UNKNOWN;
}

static void refresh_bs_crc(void) {
    if (g_bs && g_bs->CalculateCrc32) {
        g_bs->Hdr.CRC32 = 0;
        UINT32 crc = 0;
        g_bs->CalculateCrc32(g_bs, g_bs->Hdr.HeaderSize, &crc);
        g_bs->Hdr.CRC32 = crc;
    }
}

static void check_escape_bypass(void) {
    EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *ex = NULL;
    if (g_bs && g_st) {
        EFI_STATUS st = EFI_NOT_FOUND;
        if (g_st->ConsoleInHandle) {
            st = g_bs->HandleProtocol(g_st->ConsoleInHandle, &g_text_in_ex_guid, (VOID **)&ex);
        }
        if (EFI_ERROR(st) || !ex) {
            st = g_bs->LocateProtocol(&g_text_in_ex_guid, NULL, (VOID **)&ex);
        }
        if (!EFI_ERROR(st) && ex && ex->ReadKeyStrokeEx) {
            EFI_KEY_DATA kd;
            memset(&kd, 0, sizeof(kd));
            EFI_STATUS rst = ex->ReadKeyStrokeEx(ex, &kd);
            /* Modifiers (Ctrl) can be populated even when ReadKeyStrokeEx returns EFI_NOT_READY. */
            if (rst == EFI_SUCCESS || rst == EFI_NOT_READY) {
                UINT32 shift = kd.KeyState.KeyShiftState;
                if (((shift & EFI_SHIFT_STATE_VALID) &&
                     (shift & (EFI_LEFT_CONTROL_PRESSED | EFI_RIGHT_CONTROL_PRESSED))) ||
                    (rst == EFI_SUCCESS && kd.Key.ScanCode == SCAN_ESC)) {
                    g_bypass_requested = 1;
                    return;
                }
            }
            return;
        }
    }
    EFI_INPUT_KEY key;
    if (con_try_read_key(&key) && key.ScanCode == SCAN_ESC) {
        g_bypass_requested = 1;
    }
}

static uint32_t read_nvram_u32_with_attrs(CHAR16 *name, uint32_t def_val, UINT32 *attrs_out) {
    if (attrs_out) *attrs_out = 0;
    if (!g_st || !g_st->RuntimeServices || !g_st->RuntimeServices->GetVariable) {
        return def_val;
    }
    uint8_t buf[32];
    memset(buf, 0, sizeof(buf));
    UINTN sz = sizeof(buf);
    EFI_STATUS st = g_st->RuntimeServices->GetVariable(name, &g_ochv_nvram_guid, attrs_out, &sz, buf);
    if (EFI_ERROR(st) || sz == 0) {
        return def_val;
    }
    if (buf[0] >= '0' && buf[0] <= '9') {
        uint32_t val = 0;
        for (UINTN i = 0; i < sz && buf[i] >= '0' && buf[i] <= '9'; i++) {
            uint32_t digit = (uint32_t)(buf[i] - '0');
            if (val > (UINT32_MAX - digit) / 10U) return UINT32_MAX;
            val = val * 10U + digit;
        }
        return val;
    }
    if (sz == 4U) {
        return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
               ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    }
    return (uint32_t)buf[0];
}

static EFI_STATUS EFIAPI hook_load_image(
    BOOLEAN BootPolicy, EFI_HANDLE ParentImageHandle,
    EFI_DEVICE_PATH_PROTOCOL *DevicePath, VOID *SourceBuffer,
    UINTN SourceSize, EFI_HANDLE *ImageHandle) {
    if (!g_hv_activated) {
        uint8_t os = classify_device_path(DevicePath);
        if (os != HV_OS_UNKNOWN && g_hv) {
            g_hv->target_os = os;
            g_bypass_requested = 0;
            if (os == HV_OS_MACOS) {
                check_escape_bypass();
                if (g_inject_fallback_args && g_fallback_args[0] &&
                    g_st && g_st->RuntimeServices &&
                    g_st->RuntimeServices->GetVariable &&
                    g_st->RuntimeServices->SetVariable) {
                    char ba_buf[1024];
                    memset(ba_buf, 0, sizeof(ba_buf));
                    UINTN ba_sz = sizeof(ba_buf) - 1U;
                    UINT32 attrs = 7U;
                    EFI_STATUS gst = g_st->RuntimeServices->GetVariable(
                        L"boot-args", &g_apple_boot_guid, &attrs, &ba_sz, ba_buf);
                    if (EFI_ERROR(gst)) {
                        ba_buf[0] = '\0';
                        ba_sz = 0U;
                        attrs = 7U;
                    }
                    while (ba_sz > 0U && ba_buf[ba_sz - 1U] == '\0') {
                        ba_sz--;
                    }
                    while (ba_sz > 0U && (ba_buf[ba_sz - 1U] == ' ' || ba_buf[ba_sz - 1U] == '\t')) {
                        ba_sz--;
                    }
                    UINTN fb_len = 0U;
                    while (g_fallback_args[fb_len] && fb_len < sizeof(g_fallback_args) - 1U) {
                        fb_len++;
                    }
                    UINTN sep = (ba_sz > 0U) ? 1U : 0U;
                    if (ba_sz + sep + fb_len + 1U <= sizeof(ba_buf)) {
                        if (sep) ba_buf[ba_sz++] = ' ';
                        for (UINTN k = 0; k < fb_len; k++) {
                            ba_buf[ba_sz++] = g_fallback_args[k];
                        }
                        ba_buf[ba_sz++] = '\0';
                        g_st->RuntimeServices->SetVariable(
                            L"boot-args", &g_apple_boot_guid, attrs ? attrs : 7U, ba_sz, ba_buf);
                        con_printf("[OC-HV] Trial fallback active; appended boot-args: %s\n", g_fallback_args);
                    }
                    g_inject_fallback_args = 0;
                }
            }
        }
    }
    return g_orig_load_image(BootPolicy, ParentImageHandle, DevicePath,
                             SourceBuffer, SourceSize, ImageHandle);
}

static EFI_STATUS EFIAPI hook_start_image(
    EFI_HANDLE ImageHandle, UINTN *ExitDataSize, CHAR16 **ExitData) {
    if (!g_hv_activated) {
        EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
        if (g_hv && g_bs->HandleProtocol(ImageHandle, &g_loaded_img_guid, (VOID **)&li) == EFI_SUCCESS && li) {
            uint8_t os = classify_device_path(li->FilePath);
            if (os != HV_OS_UNKNOWN) {
                g_hv->target_os = os;
                if (os == HV_OS_MACOS) {
                    check_escape_bypass();
                }
            }
        }
    }
    return g_orig_start_image(ImageHandle, ExitDataSize, ExitData);
}

typedef struct {
    uint32_t cpu_id;
    int      rc;
} AP_LAUNCH_CTX;

static VOID EFIAPI ap_subvert_only(VOID *arg) {
    AP_LAUNCH_CTX *ctx = (AP_LAUNCH_CTX *)arg;
    ctx->rc = hv_subvert_cpu(g_hv, ctx->cpu_id);
}

static VOID EFIAPI ap_devirt_only(VOID *arg) {
    (void)arg;
    asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_DEVIRT, 0, 0, NULL);
}

static void activate_hypervisor_for_macos(void) {
    if (!g_hv || !g_hv->initialized || g_hv_activated) {
        return;
    }

    /* Optionally activate Ring -1 xHCI DbC before subversion if EFI\OC\ochv.dbc is enabled. */
    if (g_dbc_requested && g_txhc_pci && g_hv->txhc_present && g_hv->txhc_bar0 && g_hv->txhc_dbc_offset) {
        g_txhc_pci->Attributes(g_txhc_pci, EfiPciIoAttributeOperationEnable,
                               EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_BUS_MASTER, NULL);
        if (hv_start_ring_minus1_dbc(g_hv) == 0) {
            con_printf("[OC-HV] Ring -1 xHCI DbC active on TXHC (off=0x%x).\n", g_hv->txhc_dbc_offset);
        } else {
            con_puts("[OC-HV] WARNING: hv_start_ring_minus1_dbc failed; continuing without DbC.\n");
        }
    } else {
        /* Leave TXHC untouched so native USB-NCM / Type-C works identically in macOS & Windows. */
        (void)g_txhc_pci;
    }

    EFI_MP_SERVICES_PROTOCOL *mp = NULL;
    UINTN total_cpus = 1, enabled = 1, bsp_idx = 0;
    if (g_bs->LocateProtocol(&g_mp_guid, NULL, (VOID **)&mp) == EFI_SUCCESS && mp) {
        mp->GetNumberOfProcessors(mp, &total_cpus, &enabled);
        mp->WhoAmI(mp, &bsp_idx);
        if (total_cpus > HV_MAX_CPUS) total_cpus = HV_MAX_CPUS;
    }
    g_hv->cpu_count = (uint32_t)total_cpus;

    /* Subvert all APs first, then BSP. Roll back if any enabled AP fails. */
    uint8_t ap_ok[HV_MAX_CPUS];
    memset(ap_ok, 0, sizeof(ap_ok));
    bool all_aps_ok = true;
    for (UINTN i = 0; i < total_cpus; i++) {
        if (i == bsp_idx || !mp) continue;
        EFI_PROCESSOR_INFORMATION pi;
        memset(&pi, 0, sizeof(pi));
        if (mp->GetProcessorInfo(mp, i, &pi) == EFI_SUCCESS &&
            (pi.StatusFlag & PROCESSOR_ENABLED_BIT)) {
            AP_LAUNCH_CTX ctx = { (uint32_t)i, -1 };
            BOOLEAN fin = 0;
            EFI_STATUS ast = mp->StartupThisAP(mp, ap_subvert_only, i, NULL, 2000000, &ctx, &fin);
            if (!EFI_ERROR(ast) && fin && ctx.rc == 0) {
                ap_ok[i] = 1U;
            } else {
                all_aps_ok = false;
                con_printf("[OC-HV] AP %u subversion failed (st=0x%lx fin=%u rc=%d); rolling back.\n",
                           (unsigned)i, (unsigned long)ast, (unsigned)fin, ctx.rc);
                break;
            }
        }
    }

    if (!all_aps_ok) {
        for (UINTN i = 0; i < total_cpus; i++) {
            if (ap_ok[i] && mp) {
                BOOLEAN fin = 0;
                mp->StartupThisAP(mp, ap_devirt_only, i, NULL, 2000000, NULL, &fin);
            }
        }
        return;
    }

    uint32_t boot_wdt_sec = (g_hv->boot_wdt_enabled && g_hv->boot_wdt_sec > 0)
                            ? g_hv->boot_wdt_sec : 0U;

    if (hv_subvert_cpu(g_hv, (uint32_t)bsp_idx) == 0) {
        g_hv_activated = 1;
        g_hv->active = 1;
        /* Hide TXHC BAR0 in EPT01 only when DbC is active; keep EfiReservedMemoryType mapped. */
        asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_PROTECT, 0, 0, NULL);
        if (boot_wdt_sec > 0U) {
            asm_vmcall(OCHV_HC_MAGIC, OCHV_HC_WDT_ARM,
                       (uint64_t)boot_wdt_sec * 1000ULL,
                       OCHV_CMD_REBOOT_ACPI, NULL);
        }
    } else {
        for (UINTN i = 0; i < total_cpus; i++) {
            if (ap_ok[i] && mp) {
                BOOLEAN fin = 0;
                mp->StartupThisAP(mp, ap_devirt_only, i, NULL, 2000000, NULL, &fin);
            }
        }
    }
}

static EFI_STATUS EFIAPI hook_exit_boot_services(EFI_HANDLE ImageHandle, UINTN MapKey) {
    if (!g_hv_activated && g_hv) {
        if (g_hv->target_os == HV_OS_UNKNOWN && ImageHandle) {
            EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
            if (g_bs->HandleProtocol(ImageHandle, &g_loaded_img_guid, (VOID **)&li) == EFI_SUCCESS && li) {
                uint8_t os = classify_device_path(li->FilePath);
                if (os != HV_OS_UNKNOWN) {
                    g_hv->target_os = os;
                }
            }
        }
        check_escape_bypass();
        /* OS isolation: activate ONLY when booting macOS and ESC bypass not pressed. */
        if (!g_bypass_requested && g_hv->target_os == HV_OS_MACOS) {
            activate_hypervisor_for_macos();
        }
    }
    return g_orig_exit_boot_services(ImageHandle, MapKey);
}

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
            }
        }
        g_bs->FreePool(handles);
    }

    for (UINTN i = 0; i < g_st->NumberOfTableEntries; i++) {
        if (!efi_guid_eq(&g_st->ConfigurationTable[i].VendorGuid, &g_acpi20_guid)) continue;
        ACPI_RSDP_V2 *rsdp = (ACPI_RSDP_V2 *)g_st->ConfigurationTable[i].VendorTable;
        if (!rsdp || memcmp(rsdp->Signature, "RSD PTR ", 8) != 0 || !rsdp->XsdtAddress) break;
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

static EFI_FILE_PROTOCOL *try_open_oc_root(EFI_HANDLE dev_handle) {
    if (!dev_handle || !g_bs) return NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    if (g_bs->HandleProtocol(dev_handle, &g_sfs_guid, (VOID **)&sfs) != EFI_SUCCESS ||
        !sfs || !sfs->OpenVolume) {
        return NULL;
    }
    EFI_FILE_PROTOCOL *root = NULL;
    if (sfs->OpenVolume(sfs, &root) != EFI_SUCCESS || !root || !root->Open) {
        return NULL;
    }
    CHAR16 marker[] = L"EFI\\OC\\Drivers\\OcHv.efi";
    EFI_FILE_PROTOCOL *probe = NULL;
    if (root->Open(root, &probe, marker, EFI_FILE_MODE_READ, 0) == EFI_SUCCESS && probe) {
        probe->Close(probe);
        return root;
    }
    root->Close(root);
    return NULL;
}

static uint32_t read_usb_u32_file(EFI_FILE_PROTOCOL *root, CHAR16 *path) {
    if (!root || !root->Open || !path) return 0U;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS || !f) {
        return 0U;
    }
    uint8_t buf[32];
    memset(buf, 0, sizeof(buf));
    UINTN sz = 31U;
    EFI_STATUS rst = f->Read ? f->Read(f, &sz, buf) : EFI_UNSUPPORTED;
    f->Close(f);
    if (EFI_ERROR(rst) || sz == 0U) {
        return 0U;
    }
    uint32_t val = 0U;
    UINTN i = 0;
    while (i < sz && i < 31U &&
           (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) {
        i++;
    }
    for (; i < sz && i < 31U; i++) {
        if (buf[i] >= 48U && buf[i] <= 57U) {
            uint32_t digit = (uint32_t)(buf[i] - 48U);
            if (val > (UINT32_MAX - digit) / 10U) return UINT32_MAX;
            val = val * 10U + digit;
        } else {
            break;
        }
    }
    return val;
}

static void read_usb_ascii_file(EFI_FILE_PROTOCOL *root, CHAR16 *path, char *out, UINTN out_cap) {
    if (!out || out_cap == 0U) return;
    out[0] = '\0';
    if (!root || !root->Open || !path) return;
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS || !f) {
        return;
    }
    UINTN max_read = (out_cap > 121U) ? 120U : (out_cap - 1U);
    UINTN sz = max_read;
    EFI_STATUS rst = f->Read ? f->Read(f, &sz, out) : EFI_UNSUPPORTED;
    f->Close(f);
    if (EFI_ERROR(rst) || sz == 0U) {
        out[0] = '\0';
        return;
    }
    UINTN w = 0U;
    for (UINTN i = 0U; i < sz && i < max_read; i++) {
        char c = out[i];
        if (c == '\0' || c == '\r' || c == '\n') break;
        if ((unsigned char)c >= 0x20U && (unsigned char)c <= 0x7EU) {
            out[w++] = c;
        }
    }
    while (w > 0U && (out[w - 1U] == ' ' || out[w - 1U] == '\t')) {
        w--;
    }
    out[w] = '\0';
}

static void handle_usb_aux_flags(EFI_FILE_PROTOCOL *root) {
    if (!root || !root->Open) return;

    CHAR16 dbc_path[] = L"EFI\\OC\\ochv.dbc";
    if (read_usb_u32_file(root, dbc_path) != 0U) {
        g_dbc_requested = 1;
    }

    CHAR16 trial_path[] = L"EFI\\OC\\ochv.trial";
    EFI_FILE_PROTOCOL *tf = NULL;
    if (root->Open(root, &tf, trial_path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS && tf) {
        uint32_t tval = 0U;
        char tbuf[16];
        memset(tbuf, 0, sizeof(tbuf));
        UINTN tsz = 15U;
        if (tf->Read && tf->Read(tf, &tsz, tbuf) == EFI_SUCCESS && tsz > 0U) {
            for (UINTN i = 0U; i < tsz; i++) {
                if (tbuf[i] >= '0' && tbuf[i] <= '9') {
                    tval = tval * 10U + (uint32_t)(tbuf[i] - '0');
                } else if (tbuf[i] == ' ' || tbuf[i] == '\t') {
                    continue;
                } else {
                    break;
                }
            }
        }
        if (tval == 1U) {
            /* Delete & recreate with "2\n" so no stale trailing bytes remain. */
            tf->Delete(tf);
            if (root->Flush) root->Flush(root);
            EFI_FILE_PROTOCOL *nw = NULL;
            if (root->Open(root, &nw, trial_path,
                           EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0) == EFI_SUCCESS && nw) {
                char two[2] = { '2', '\n' };
                UINTN wsz = 2U;
                if (nw->Write) nw->Write(nw, &wsz, two);
                if (nw->Flush) nw->Flush(nw);
                nw->Close(nw);
            }
            if (root->Flush) root->Flush(root);
            con_puts("[OC-HV] Trial boot #1 armed (ochv.trial: 1 -> 2).\n");
        } else if (tval >= 2U) {
            tf->Delete(tf);
            if (root->Flush) root->Flush(root);
            CHAR16 fb_path[] = L"EFI\\OC\\ochv.fallback";
            read_usb_ascii_file(root, fb_path, g_fallback_args, sizeof(g_fallback_args));
            if (g_fallback_args[0]) {
                g_inject_fallback_args = 1;
                con_printf("[OC-HV] Trial boot #2 recovery! Will inject: %s\n", g_fallback_args);
            } else {
                con_puts("[OC-HV] Trial boot #2 detected (ochv.trial cleared; no ochv.fallback).\n");
            }
        } else {
            tf->Close(tf);
        }
    }
}

static uint32_t check_usb_activation_flag(EFI_HANDLE ImageHandle, uint32_t *wdt_sec_out) {
    if (wdt_sec_out) *wdt_sec_out = 0U;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    if (ImageHandle && g_bs->HandleProtocol(ImageHandle, &g_loaded_img_guid, (VOID **)&li) == EFI_SUCCESS &&
        li && li->DeviceHandle) {
        root = try_open_oc_root(li->DeviceHandle);
    }
    if (!root) {
        UINTN count = 0;
        EFI_HANDLE *handles = NULL;
        if (g_bs->LocateHandleBuffer(ByProtocol, &g_sfs_guid, NULL, &count, &handles) == EFI_SUCCESS &&
            handles) {
            for (UINTN i = 0; i < count; i++) {
                root = try_open_oc_root(handles[i]);
                if (root) break;
            }
            g_bs->FreePool(handles);
        }
    }
    if (!root) return 0U;

    handle_usb_aux_flags(root);

    CHAR16 en_path[] = L"EFI\\OC\\ochv.enabled";
    CHAR16 wdt_path[] = L"EFI\\OC\\ochv.wdt";
    EFI_FILE_PROTOCOL *f = NULL;
    if (root->Open(root, &f, en_path, EFI_FILE_MODE_READ, 0) == EFI_SUCCESS && f) {
        f->Close(f);
        uint32_t en_val = read_usb_u32_file(root, en_path);
        if (en_val != 0U) {
            if (wdt_sec_out) *wdt_sec_out = read_usb_u32_file(root, wdt_path);
            root->Close(root);
            return 1U;
        }
    }

    CHAR16 once_path[] = L"EFI\\OC\\ochv.once";
    f = NULL;
    if (root->Open(root, &f, once_path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS && f) {
        EFI_STATUS dst = f->Delete(f); /* UEFI Delete() always closes f. */
        if (root->Flush) root->Flush(root);
        if (dst != EFI_SUCCESS) {
            root->Close(root);
            con_puts("[OC-HV] WARNING: failed to delete EFI\\OC\\ochv.once; staying standby.\n");
            return 0U;
        }
        if (wdt_sec_out) *wdt_sec_out = read_usb_u32_file(root, wdt_path);
        root->Close(root);
        return 2U;
    }

    root->Close(root);
    return 0U;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    g_st = SystemTable;
    g_bs = SystemTable->BootServices;
    con_init(SystemTable);

    uint32_t usb_wdt = 0U;
    uint32_t usb_mode = check_usb_activation_flag(ImageHandle, &usb_wdt);
    uint32_t nv_enable = read_nvram_u32_with_attrs(L"OcHvEnable", 0U, NULL);
    if (usb_mode == 0U && nv_enable == 0U) {
        con_puts("[OC-HV] Standby (no EFI\\OC\\ochv.enabled or ochv.once).\n");
        return EFI_SUCCESS;
    }
    if (usb_mode == 2U) {
        con_puts("[OC-HV] One-shot mode: EFI\\OC\\ochv.once consumed & deleted.\n");
    } else if (usb_mode == 1U) {
        con_puts("[OC-HV] Enabled via EFI\\OC\\ochv.enabled.\n");
    } else {
        con_puts("[OC-HV] Enabled via NVRAM OcHvEnable=1.\n");
    }

    uint32_t bwdt = (usb_wdt > 0U) ? usb_wdt : read_nvram_u32_with_attrs(L"OcHvBootWdtSec", 0U, NULL);
    if (bwdt > 0U) {
        if (bwdt < 15U) bwdt = 15U;
        if (bwdt > 600U) bwdt = 600U;
    }

    /* Pre-allocate everything in EfiReservedMemoryType so ExitBootServices MapKey stays valid. */
    UINTN hv_pages = (sizeof(HV_GLOBAL) + 4095U) / 4096U;
    UINTN pool_pages = HV_PAGE_POOL_PAGES;
    UINTN dma_pages = DBC_DMA_MIN_BYTES / 4096U;
    uint64_t pool_pa = 0;
    uint64_t dma_pa = 0xFFFFFFFFULL;

    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiReservedMemoryType, hv_pages, &g_hv_pa))) {
        con_puts("[OC-HV] Reserved memory allocation failed; driver staying inactive.\n");
        return EFI_SUCCESS;
    }
    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiReservedMemoryType, pool_pages, &pool_pa))) {
        g_bs->FreePages(g_hv_pa, hv_pages);
        g_hv_pa = 0;
        con_puts("[OC-HV] Reserved memory allocation failed; driver staying inactive.\n");
        return EFI_SUCCESS;
    }
    EFI_STATUS dma_st = g_bs->AllocatePages(AllocateMaxAddress, EfiReservedMemoryType, dma_pages, &dma_pa);

    g_hv = (HV_GLOBAL *)(uintptr_t)g_hv_pa;
    g_hv_bytes = (uint64_t)hv_pages * 4096ULL;
    memset(g_hv, 0, g_hv_bytes);
    g_hv->preempt_bsp_only = 1;
    g_hv->keep_ap_awake_pre_sipi = 1;
    g_hv->boot_diag_bar = 0;
    g_hv->dbc_requested = g_dbc_requested;
    {
        uint64_t khz = 2400000ULL;
        if (g_bs && g_bs->Stall) {
            uint64_t t0 = rdtsc();
            g_bs->Stall(10000);
            uint64_t t1 = rdtsc();
            uint64_t meas = (t1 > t0) ? ((t1 - t0) / 10ULL) : 0ULL;
            if (meas >= 500000ULL && meas <= 10000000ULL) {
                khz = meas;
            }
        }
        g_hv->tsc_khz = khz;
    }
    {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
        if (g_bs->LocateProtocol(&g_gop_guid, NULL, (VOID **)&gop) == EFI_SUCCESS &&
            gop && gop->Mode && gop->Mode->Info && gop->Mode->FrameBufferBase != 0) {
            g_hv->fb_pa = gop->Mode->FrameBufferBase;
            g_hv->fb_width = gop->Mode->Info->HorizontalResolution;
            g_hv->fb_height = gop->Mode->Info->VerticalResolution;
            g_hv->fb_stride = gop->Mode->Info->PixelsPerScanLine;
        }
    }
    if (bwdt > 0U) {
        g_hv->boot_wdt_enabled = 1;
        g_hv->boot_wdt_sec = bwdt;
    }
    if (dma_st == EFI_SUCCESS) {
        g_hv->dbc_dma_va = (uint8_t *)(uintptr_t)dma_pa;
        g_hv->dbc_dma_pa = dma_pa;
    }

    discover_pci_and_acpi(g_hv);
    if (hv_init_global(g_hv, (void *)(uintptr_t)pool_pa, pool_pa, (uint32_t)pool_pages,
                       g_hv, g_hv_pa, g_hv_bytes) != 0) {
        con_puts("[OC-HV] hv_init_global failed; driver staying inactive.\n");
        if (dma_st == EFI_SUCCESS) {
            g_bs->FreePages(dma_pa, dma_pages);
        }
        g_bs->FreePages(pool_pa, pool_pages);
        g_bs->FreePages(g_hv_pa, hv_pages);
        g_hv = NULL;
        g_hv_pa = 0;
        g_hv_bytes = 0;
        return EFI_SUCCESS;
    }

    /* Install boot-time hooks for OS isolation (macOS only by default). */
    g_orig_load_image = g_bs->LoadImage;
    g_orig_start_image = g_bs->StartImage;
    g_orig_exit_boot_services = g_bs->ExitBootServices;
    g_bs->LoadImage = hook_load_image;
    g_bs->StartImage = hook_start_image;
    g_bs->ExitBootServices = hook_exit_boot_services;
    refresh_bs_crc();

    con_printf("[OC-HV] Loaded (macOS-only; boot_wdt=%us; hold Ctrl to bypass).\n", (unsigned)bwdt);
    return EFI_SUCCESS;
}
