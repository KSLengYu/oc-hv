CC       := clang
PYTHON   := python3
BUILD    := build

CFLAGS   := -target x86_64-unknown-windows \
            -ffreestanding \
            -fno-stack-protector \
            -mno-red-zone \
            -mno-stack-arg-probe \
            -mno-mmx -mno-sse -mno-sse2 -mno-avx -msoft-float \
            -fno-asynchronous-unwind-tables \
            -fshort-wchar \
            -O2 \
            -Wall -Wextra -Werror \
            -Iinclude

MEM_CFLAGS := $(CFLAGS) -fno-builtin
ASFLAGS    := -target x86_64-unknown-windows

LLD_LINK := $(shell command -v lld-link 2>/dev/null)
HOST_ARCH_FLAGS := $(if $(filter Darwin,$(shell uname -s)),-target x86_64-apple-darwin,)

COMMON_OBJS := \
	$(BUILD)/mem.obj \
	$(BUILD)/console.obj \
	$(BUILD)/xhci_dbc.obj

HV_OBJS := \
	$(BUILD)/vmx_asm.obj \
	$(BUILD)/paging_ept.obj \
	$(BUILD)/vmx.obj \
	$(BUILD)/nested.obj

PROBE_EFI := $(BUILD)/OcHvProbe.efi
TEST_EFI  := $(BUILD)/OcHvTest.efi
DRV_EFI := $(BUILD)/OcHv.efi
AGENTD  := $(BUILD)/ochv-agentd

.PHONY: all test clean

all: $(PROBE_EFI) $(TEST_EFI) $(DRV_EFI) $(AGENTD)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/mem.obj: src/common/mem.c | $(BUILD)
	$(CC) $(MEM_CFLAGS) -c $< -o $@

$(BUILD)/console.obj: src/common/console.c include/console.h include/uefi.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/xhci_dbc.obj: src/common/xhci_dbc.c include/xhci_dbc.h include/arch_x86.h include/protocol.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/vmx_asm.obj: src/hv/vmx_asm.S | $(BUILD)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/paging_ept.obj: src/hv/paging_ept.c include/hv.h include/vmx.h include/nested.h include/arch_x86.h include/uefi.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/vmx.obj: src/hv/vmx.c include/hv.h include/vmx.h include/nested.h include/arch_x86.h include/protocol.h include/xhci_dbc.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/nested.obj: src/hv/nested.c include/hv.h include/vmx.h include/nested.h include/arch_x86.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/probe_main.obj: src/probe/main.c include/uefi.h include/arch_x86.h include/console.h include/xhci_dbc.h include/protocol.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/test_main.obj: src/test_app/main.c include/uefi.h include/arch_x86.h include/console.h include/xhci_dbc.h include/protocol.h include/hv.h include/nested.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/drv_main.obj: src/driver/main.c include/uefi.h include/arch_x86.h include/console.h include/xhci_dbc.h include/hv.h include/nested.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(PROBE_EFI): $(COMMON_OBJS) $(BUILD)/probe_main.obj tools/coff2efi.py
ifdef LLD_LINK
	$(LLD_LINK) /release /subsystem:efi_application /entry:efi_main /out:$@ $(COMMON_OBJS) $(BUILD)/probe_main.obj
else
	$(PYTHON) tools/coff2efi.py --entry efi_main --subsystem app -o $@ $(COMMON_OBJS) $(BUILD)/probe_main.obj
endif
	$(PYTHON) tools/coff2efi.py --verify $@

$(TEST_EFI): $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/test_main.obj tools/coff2efi.py
ifdef LLD_LINK
	$(LLD_LINK) /release /subsystem:efi_application /entry:efi_main /out:$@ $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/test_main.obj
else
	$(PYTHON) tools/coff2efi.py --entry efi_main --subsystem app -o $@ $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/test_main.obj
endif
	$(PYTHON) tools/coff2efi.py --verify $@

$(DRV_EFI): $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/drv_main.obj tools/coff2efi.py
ifdef LLD_LINK
	$(LLD_LINK) /release /subsystem:efi_runtime_driver /entry:efi_main /out:$@ $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/drv_main.obj
else
	$(PYTHON) tools/coff2efi.py --entry efi_main --subsystem runtime -o $@ $(COMMON_OBJS) $(HV_OBJS) $(BUILD)/drv_main.obj
endif
	$(PYTHON) tools/coff2efi.py --verify $@

$(AGENTD): macos/ochv_agentd.c | $(BUILD)
	$(CC) $(HOST_ARCH_FLAGS) -O2 -Wall -Wextra -Werror $< -o $@

test: | $(BUILD)
	$(PYTHON) tests/test_coff2efi.py
	$(PYTHON) tests/test_parse_hii.py
	$(CC) $(HOST_ARCH_FLAGS) -O2 -Wall -Wextra -Werror -Iinclude tests/test_mtrr_ept.c src/hv/paging_ept.c -o $(BUILD)/test_mtrr_ept
	$(BUILD)/test_mtrr_ept

clean:
	rm -rf $(BUILD)
