[English](README.md)

# oc-hv

给 Intel VT-x OpenCore 笔记本用的 UEFI x86_64 Ring -1 轻量 Hypervisor（`EFI_RUNTIME_SERVICES_DRIVER`），目前在联想拯救者（Core Ultra 7 255HX，8P+12E 共 20 核，macOS 26.7.3 Hybrid+MUX，Intel Xe-LPG + RTX 5070 Laptop GPU）上实测。

## 功能

- 20 核 L0 VT-x + 4TB EPT01 等值映射 + 仅 BSP 启用 50ms 抢占定时器（`preempt_bsp_only=1`）。
- 支持 Nested VT-x（`src/hv/nested.c`，VMCS12 模拟 + 惰性 Shadow EPT02），保持 macOS `kern.hv_support = 1`，并按当前核真实 MSR 响应。
- 按位精确匹配可变 MTRR、拆分 `0..1MB` Fixed MTRR 至 4KB，仅拦截 MTRR MSR 写入并在运行时同步 EPT01（兼容 RTX 5070 唤醒后动态放置 8GB BAR1 `@0x3fc00000000`）。
- 开启 `PIN_BASED_NMI_EXITING | PIN_BASED_VIRTUAL_NMIS`，Host 侧 `asm_host_nmi_stub` 记录并重注入 NMI，同时保存重注入 `VMCS_IDT_VECTORING_INFO`。
- 对 `< 4TB` 范围内的可恢复 `EPT_MISCONFIG (49)` / `EPT_VIOLATION` 做有限次（`< 4`）自愈，三重错误在 `wdt_armed || !dbc_active` 时直接硬重启。
- 引导隔离：仅对 macOS `boot.efi` 激活，跳过 Windows `bootmgfw.efi` 和按住 `Ctrl`/`ESC` 的绕过启动。
- 使用 FAT32 U 盘触发文件（`EFI\OC\ochv.enabled` 写入非零整数如 `1`、`EFI\OC\ochv.once`、`EFI\OC\ochv.wdt`）控制开关和启动看门狗时长；无触发文件时回退读取 `OCHV_NVRAM_GUID`（`OcHvEnable` 默认 `0`，`OcHvBootWdtSec` 默认 `0`）。
- 不占用 `TXHC`，原生 USB-C 与 USB 2.0 **USB-NCM** 均可用；控制端通过 HTTP 访问 **ochv-agentd**（默认监听 `127.0.0.1:17480`，远程访问传 `--bind <ip>` 并配合 `OCHV_TOKEN` 或 `--token-file` Bearer 鉴权）查状态、续租或触发 ACPI `0xB2 <- 0xFB` 硬重启。`acpi/SSDT-NO-TXHC.dsl` 仅用于旧 USB 3.x DbC 模式，与 `TXHC` 原生 USB-NCM 互斥。

## 255HX 实测

- **OcHvTest.efi**：`20/20 cores subverted & passed CPUID/VMCALL`、看门狗自检 `PASS`、Nested VT-x（L1->L2 + Shadow EPT02）`PASS`，按 `Q` 执行 `VMXOFF` 正常返回 OpenCore。
- macOS 26.7.3 Hybrid+MUX 启动：`hv_active: true`、`hw.ncpu: 20`、`kern.hv_support: 1`，`legion-dgpu on` 正常枚举 RTX 5070 且无新增 panic，`com.ochv.boot-ok.plist` 自动解除引导看门狗。
- USB 2.0 NCM（M1 Pro `en4` <-> 255HX `en5`）：ICMP 0% 丢包平均 `0.743ms`，`POST /force-reboot` 触发 ACPI `0xB2 <- 0xFB` 硬重启，`last reboot shutdown` 无 `shutdown time` 记录。
- 在开启 UEFI 安全启动（`SecureBoot=1`、`SetupMode=0`）下，签名后的 **OcHv.efi** 正常加载运行。

## 产物

- **build/OcHvProbe.efi**：硬件/VMX/PCI/ACPI/HII 探测工具（`[E]` 写 U 盘 `ochv_dump`；`[X]` 与 `[U]` 会调用 `SetVariable` 改写硬编码的 255HX Insyde `SaSetup`/`PchSetup`/`Setup` NVRAM 偏移来开关 xDCI，其他机型勿按）。
- **build/OcHvTest.efi**：20 核 L0、看门狗和 Nested VT-x 自检工具。
- **build/OcHv.efi**：OpenCore `LoadEarly=True` 运行时驱动。
- **build/ochv-agentd**：macOS 用户态守护进程，通过 `VMCALL` 提供 `boot-ok`、`status` 和 `17480` 端口 HTTP 服务。
- **host/m1p_agent_cli.py**：控制端 CLI，支持 USB-NCM/Wi-Fi（`net-status`、`net-lease`、`net-reboot`、`net-watch`）及可选 USB 3.x DbC。

## 编译与测试

```sh
make clean && make && make test
```

所有 HV 目标文件均带 `-mno-mmx -mno-sse -mno-sse2 -mno-avx -msoft-float -Wall -Wextra -Werror`。

## 使用

1. 先在 OpenCore 工具栏跑 **build/OcHvTest.efi**，确认自检全部 `[PASS]` 且按 `Q` 能正常返回选单。
2. 将 **build/OcHv.efi** 放进 `EFI/OC/Drivers/`，设为 `Enabled=True`、`LoadEarly=True`。
3. 在 OpenCore U 盘创建开关文件：
   - `EFI/OC/ochv.enabled` 写入 `1`（或用 `EFI/OC/ochv.once` 只生效一次，加载后自动删除）。
   - `EFI/OC/ochv.wdt` 写入 `120`（引导看门狗秒数，范围 `15..600`）。
4. 安装进系统自动解除看门狗的守护任务：

```sh
sudo install -m 755 build/ochv-agentd /usr/local/bin/ochv-agentd
sudo install -m 644 macos/com.ochv.boot-ok.plist /Library/LaunchDaemons/com.ochv.boot-ok.plist
```

5. 需要运行时双机租约看门狗时手动启动：

```sh
./build/ochv-agentd serve --bind <usb-ncm-ip> --token-file /etc/ochv.token --wdt-sec 20 --lease-mode --lease-sec 25 --mode acpi
python3 host/m1p_agent_cli.py --token-file /etc/ochv.token net-watch --host <255hx-ip> --lease-sec 25 --dry-run
```

## 安全启动

UEFI 安全启动密钥导入、EFI 签名和 **WinNative.efi** 已拆至独立仓库 [KSLengYu/OpenCore-SecureBoot](https://github.com/KSLengYu/OpenCore-SecureBoot)。开启安全启动时用 `../OpenCore-SecureBoot/tools/secboot.py sign-pe` 给 `build/OcHv.efi` 签名即可。

## 局限

- 目前仅在 Core Ultra 7 255HX 和 macOS 26.7.3（25G342）实测。
- `nested.c` 已通过 `OcHvTest.efi` 自检并保留 `kern.hv_support = 1`，尚未真机跑过完整 Docker/UTM 虚拟机。
- `host/m1p_agent_cli.py` 里的 `check_visual_hook()` 仍是占位函数（固定返回 `True`）。
- BSP 空闲时抢占定时器走得比墙钟慢（`arm 60; sleep 1` 实测约 250ms/s）。
