[中文](README.zh-CN.md)

# oc-hv

UEFI x86_64 Ring -1 thin hypervisor (`EFI_RUNTIME_SERVICES_DRIVER`) for Intel VT-x OpenCore laptops, tested on Lenovo Legion (Core Ultra 7 255HX, 8P+12E = 20 cores, macOS 26.7.3 Hybrid+MUX with Intel Xe-LPG and RTX 5070 Laptop GPU).

## What it does

- Subverts 20 cores under L0 VT-x with a 4TB EPT01 identity map and BSP-only 50ms preemption timer (`preempt_bsp_only=1`).
- Exposes Nested VT-x (`src/hv/nested.c`, VMCS12 + lazy Shadow EPT02) so macOS keeps `kern.hv_support = 1`, reading per-core VMX MSRs.
- Uses exact bitwise variable MTRR matching, 4KB Fixed MTRR splitting (`0..1MB`), and write-only MTRR MSR interception to sync EPT01 at runtime when PCIe GPUs place BARs dynamically (e.g., RTX 5070 8GB BAR1 at `0x3fc00000000`).
- Intercepts and re-injects NMIs (`PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS` + `asm_host_nmi_stub`) and preserves `VMCS_IDT_VECTORING_INFO` instead of dropping NMIs in VMX root mode.
- Repairs recoverable `EPT_MISCONFIG (49)` / `EPT_VIOLATION` faults (bounded streak < 4) and resets immediately on triple fault when `wdt_armed || !dbc_active`.
- Runs only for macOS `boot.efi`; skips Windows `bootmgfw.efi` and `Ctrl`/`ESC` bypass.
- Controls boot watchdog via FAT32 trigger files (`EFI\OC\ochv.enabled`, `EFI\OC\ochv.once`, `EFI\OC\ochv.wdt`) instead of custom NVRAM GUIDs.
- Leaves `TXHC` untouched so native USB-C and USB 2.0 **USB-NCM** stay usable; remote host talks to **ochv-agentd** over USB-NCM or Wi-Fi HTTP to inspect status, manage leases, or trigger ACPI `0xB2 <- 0xFB` hard reset.

## Verified on 255HX

- `OcHvTest.efi`: `20/20 cores subverted & passed CPUID/VMCALL`, Watchdog self-test PASS, Nested VT-x (L1->L2 + Shadow EPT02) PASS, `VMXOFF` returns cleanly to OpenCore.
- Live macOS 26.7.3 Hybrid+MUX boot: `hv_active: true`, `hw.ncpu: 20`, `kern.hv_support: 1`, `legion-dgpu on` enumerates RTX 5070 with zero new panics, `com.ochv.boot-ok.plist` disarms boot watchdog automatically.
- USB 2.0 NCM link (M1 Pro `en4` <-> 255HX `en5`): ICMP 0% loss avg `0.743ms`, HTTP `POST /force-reboot` triggered ACPI `0xB2 <- 0xFB` reset with zero `shutdown time` in `last reboot shutdown`.
- Under active UEFI Secure Boot (`SecureBoot=1`, `SetupMode=0`), signed **OcHv.efi** loads and runs normally.

## Targets

- **build/OcHvProbe.efi**: read-only CPU/VMX/PCI/ACPI/HII probe (writes only `ochv_dump` on USB).
- **build/OcHvTest.efi**: 20-core L0, Watchdog, and Nested VT-x self-test app (`Q` runs `VMXOFF`).
- **build/OcHv.efi**: OpenCore `LoadEarly=True` runtime services driver.
- **build/ochv-agentd**: userspace macOS daemon issuing `VMCALL` (`boot-ok`, `status`, `serve` HTTP API on port `17480`).
- **host/m1p_agent_cli.py**: remote controller for USB-NCM/Wi-Fi HTTP (`net-status`, `net-lease`, `net-reboot`, `net-watch`) and optional USB 3.x DbC.

## Build and test

```sh
make clean && make && make test
```

All hypervisor objects compile with `-mno-mmx -mno-sse -mno-sse2 -mno-avx -msoft-float -Wall -Wextra -Werror`.

## Usage

1. Test **build/OcHvTest.efi** from OpenCore Tools first and verify all checks print `[PASS]` and `Q` exits cleanly.
2. Copy **build/OcHv.efi** to `EFI/OC/Drivers/` with `Enabled=True` and `LoadEarly=True`.
3. Create trigger files on the OpenCore USB:
   - `EFI/OC/ochv.enabled` containing `1` (or `EFI/OC/ochv.once` for a single boot, auto-deleted on load).
   - `EFI/OC/ochv.wdt` containing `120` (boot watchdog seconds, range `15..600`).
4. Install the boot-ok daemon so the watchdog disarms once macOS reaches userspace:

```sh
sudo install -m 755 build/ochv-agentd /usr/local/bin/ochv-agentd
sudo install -m 644 macos/com.ochv.boot-ok.plist /Library/LaunchDaemons/com.ochv.boot-ok.plist
```

5. Optional runtime dead-man switch over USB-NCM or Wi-Fi:

```sh
./build/ochv-agentd serve --wdt-sec 20 --lease-mode --lease-sec 25 --mode acpi
python3 host/m1p_agent_cli.py net-watch --host <255hx-ip> --lease-sec 25 --dry-run
```

## Secure Boot

Secure Boot key enrollment, EFI signing, and **WinNative.efi** live in the separate companion repo [KSLengYu/OpenCore-SecureBoot](https://github.com/KSLengYu/OpenCore-SecureBoot). Sign `build/OcHv.efi` with `../OpenCore-SecureBoot/tools/secboot.py sign-pe` using your local keys.

## Limitations

- Tested only on Core Ultra 7 255HX and macOS 26.7.3 (25G342).
- `nested.c` passes `OcHvTest.efi` L1->L2 self-test and keeps `kern.hv_support = 1`, but full Docker/UTM guest VMs have not been tested under it yet.
- `check_visual_hook()` in `host/m1p_agent_cli.py` is a stub returning `True`.
- The BSP preemption timer ticks slower than wall-clock when BSP enters idle (~250ms per 1s wall-clock observed during `arm 60; sleep 1`).
