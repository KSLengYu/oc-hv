/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_PROTOCOL_H
#define OCHV_PROTOCOL_H

#include <stdint.h>

#define OCHV_USB_VID            0x1D6BU
#define OCHV_USB_PID            0x0011U
#define OCHV_MAGIC              0x5648434FU  /* "OCHV" LE */
#define OCHV_PROTO_VER          1U

#define OCHV_MODE_PROBE         1U
#define OCHV_MODE_HYPERVISOR    2U

/* Commands (Host -> Target) */
#define OCHV_CMD_PING           0x01U
#define OCHV_CMD_GET_INFO       0x02U
#define OCHV_CMD_DUMP_CPUS      0x03U
#define OCHV_CMD_REBOOT_WARM    0x10U
#define OCHV_CMD_REBOOT_COLD    0x11U
#define OCHV_CMD_REBOOT_ACPI    0x12U

/* Responses (Target -> Host) */
#define OCHV_RSP_ACK            0x80U
#define OCHV_RSP_PONG           0x81U
#define OCHV_RSP_INFO           0x82U
#define OCHV_RSP_DUMP_CPUS      0x83U
#define OCHV_RSP_ERR            0xFFU

/* Error codes */
#define OCHV_ERR_BAD_MAGIC      1U
#define OCHV_ERR_BAD_VER        2U
#define OCHV_ERR_UNKNOWN_CMD    3U
#define OCHV_ERR_UNSUPPORTED    4U

/* Info flags */
#define OCHV_INFO_VMX_MISMATCH  (1U << 0)
#define OCHV_INFO_TXHC_HAS_DBC  (1U << 1)
#define OCHV_INFO_PCH_HAS_DBC   (1U << 2)
#define OCHV_INFO_TCO_FOUND     (1U << 3)
#define OCHV_INFO_TCO_LOCKED    (1U << 4)
#define OCHV_INFO_ACPI_RESET_OK (1U << 5)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  cmd;
    uint16_t seq;
    uint32_t payload_len;
} OCHV_MSG_HDR;

typedef struct {
    uint8_t  mode;          /* OCHV_MODE_* */
    uint8_t  dbc_port;      /* DCST[31:24] */
    uint16_t core_count;
    uint32_t flags;
    uint64_t uptime_tsc;
    uint64_t echo_nonce;
} OCHV_PONG_PAYLOAD;

typedef struct {
    uint8_t  mode;
    uint8_t  p_core_count;
    uint8_t  e_core_count;
    uint8_t  total_cores;
    uint32_t flags;
    uint64_t bsp_feature_control;
    uint64_t bsp_vmx_basic;
    uint64_t bsp_vmx_ept_vpid;
    uint64_t bsp_vmx_procbased2;
    uint64_t bsp_vmx_misc;
    uint32_t txhc_dbc_offset;
    uint32_t pch_dbc_offset;
    uint32_t tco_base;
    uint32_t tco1_cnt;
    uint64_t acpi_reset_addr;
    uint8_t  acpi_reset_space;
    uint8_t  acpi_reset_val;
    uint16_t reserved;
} OCHV_INFO_PAYLOAD;

typedef struct {
    uint8_t  ack_cmd;
    uint8_t  status;
    uint16_t reserved;
} OCHV_ACK_PAYLOAD;

#define OCHV_CPU_STATE_SUBVERTED     (1U << 0)
#define OCHV_CPU_STATE_TRIPLE_FAULT  (1U << 1)
#define OCHV_CPU_STATE_WAIT_SIPI     (1U << 2)
#define OCHV_CPU_STATE_DBC_OWNER     (1U << 3)

typedef struct {
    uint8_t  cpu_id;
    uint8_t  apic_id;
    uint8_t  core_type;
    uint8_t  state_flags;
    uint32_t last_exit_reason;
    uint64_t rip;
    uint64_t rsp;
    uint64_t cr3;
    uint64_t rflags;
    uint32_t preempt_exits;
    uint32_t total_exits;
} OCHV_CPU_SNAP;

typedef struct {
    uint8_t  total_cpus;
    uint8_t  start_idx;
    uint8_t  count;
    uint8_t  mode;
    uint32_t flags;
} OCHV_DUMP_HDR;
#pragma pack(pop)

_Static_assert(sizeof(OCHV_MSG_HDR) == 12, "OCHV_MSG_HDR size");
_Static_assert(sizeof(OCHV_PONG_PAYLOAD) == 24, "OCHV_PONG_PAYLOAD size");
_Static_assert(sizeof(OCHV_INFO_PAYLOAD) == 76, "OCHV_INFO_PAYLOAD size");
_Static_assert(sizeof(OCHV_ACK_PAYLOAD) == 4, "OCHV_ACK_PAYLOAD size");
_Static_assert(sizeof(OCHV_CPU_SNAP) == 48, "OCHV_CPU_SNAP size");
_Static_assert(sizeof(OCHV_DUMP_HDR) == 8, "OCHV_DUMP_HDR size");

#endif /* OCHV_PROTOCOL_H */
