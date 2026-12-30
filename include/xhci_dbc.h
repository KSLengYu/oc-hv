/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#ifndef OCHV_XHCI_DBC_H
#define OCHV_XHCI_DBC_H

#include <stdint.h>
#include <stdbool.h>

/* xHCI Extended Capability IDs */
#define XHCI_EXT_CAP_DBC            0x0AU

/* xHCI DbC Register Offsets (xHCI 1.2 Section 7.6) */
#define DBC_REG_DCID                0x00U
#define DBC_REG_DCDB                0x04U
#define DBC_REG_DCERSTSZ            0x08U
#define DBC_REG_DCERSTBA            0x10U
#define DBC_REG_DCERDP              0x18U
#define DBC_REG_DCCTRL              0x20U
#define DBC_REG_DCST                0x24U
#define DBC_REG_DCPORTSC            0x28U
#define DBC_REG_DCCP                0x30U
#define DBC_REG_DCDDI1              0x38U
#define DBC_REG_DCDDI2              0x3CU

/* DCCTRL bits (xHCI 1.2 Table 7-13) */
#define DBC_CTRL_DCR                (1U << 0)   /* DbC Run (RO) */
#define DBC_CTRL_LSE                (1U << 1)   /* Link Status Event Enable (RW) */
#define DBC_CTRL_HOT                (1U << 2)   /* Halt OUT TR (RW) */
#define DBC_CTRL_HIT                (1U << 3)   /* Halt IN TR (RW) */
#define DBC_CTRL_DRC                (1U << 4)   /* DbC Run Change (RW1C) */
#define DBC_CTRL_MBS_SHIFT          16U         /* Max Burst Size (RO) */
#define DBC_CTRL_MBS_MASK           (0xFFU << 16)
#define DBC_CTRL_DEVADDR_SHIFT      24U         /* Device Address (RO) */
#define DBC_CTRL_DEVADDR_MASK       (0x7FU << 24)
#define DBC_CTRL_DCE                (1U << 31)  /* Debug Capability Enable (RW) */

/* DCST bits (xHCI 1.2 Table 7-14) */
#define DBC_ST_ER                   (1U << 0)
#define DBC_ST_PORT_SHIFT           24U
#define DBC_ST_PORT_MASK            (0xFFU << 24)

/* DCDB target values (xHCI 1.2 Table 7-10) */
#define DBC_DB_TARGET_OUT           (0U << 8)
#define DBC_DB_TARGET_IN            (1U << 8)

/* DCPORTSC change bits (RW1C) */
#define DBC_PORTSC_CCS              (1U << 0)
#define DBC_PORTSC_PED              (1U << 1)
#define DBC_PORTSC_PR               (1U << 4)
#define DBC_PORTSC_PLS_SHIFT        5U
#define DBC_PORTSC_PLS_MASK         (0xFU << 5)
#define DBC_PORTSC_CSC              (1U << 17)
#define DBC_PORTSC_PRC              (1U << 21)
#define DBC_PORTSC_PLC              (1U << 22)
#define DBC_PORTSC_CEC              (1U << 23)
#define DBC_PORTSC_W1C_MASK         (DBC_PORTSC_CSC | DBC_PORTSC_PRC | DBC_PORTSC_PLC | DBC_PORTSC_CEC)

/* DCERDP flags */
#define DBC_ERDP_EHB                (1ULL << 3)

/* TRB types */
#define XHCI_TRB_TYPE_SHIFT         10U
#define XHCI_TRB_TYPE_MASK          (0x3FU << 10)
#define XHCI_TRB_CYCLE              (1U << 0)
#define XHCI_TRB_TC                 (1U << 1)
#define XHCI_TRB_ISP                (1U << 2)
#define XHCI_TRB_IOC                (1U << 5)

#define TRB_TYPE_NORMAL             1U
#define TRB_TYPE_LINK               6U
#define TRB_TYPE_TRANSFER_EVENT     32U
#define TRB_TYPE_PORT_STATUS_CHANGE 34U

/* Transfer Event Completion Codes */
#define TRB_CC_SUCCESS              1U
#define TRB_CC_SHORT_PACKET         13U

/* DbC Endpoint IDs in Transfer Event TRB (DCI) */
#define DBC_EP_ID_OUT               2U
#define DBC_EP_ID_IN                3U

/* EP Context types */
#define DBC_EP_TYPE_BULK_OUT        2U
#define DBC_EP_TYPE_BULK_IN         6U

/* Sizing for our 64KB (16-page) DMA arena */
#define DBC_DMA_MIN_BYTES           (64U * 1024U)
#define DBC_EV_RING_TRBS            256U
#define DBC_TR_RING_TRBS            64U   /* 63 Normal + 1 Link */
#define DBC_TR_USABLE_TRBS          (DBC_TR_RING_TRBS - 1U)
#define DBC_BUF_COUNT               16U
#define DBC_BUF_SIZE                1024U

#pragma pack(push, 1)
typedef struct {
    volatile uint32_t dcid;      /* 0x00 */
    volatile uint32_t dcdb;      /* 0x04 */
    volatile uint32_t dcerstsz;  /* 0x08 */
    volatile uint32_t reserved0; /* 0x0C */
    volatile uint64_t dcerstba;  /* 0x10 */
    volatile uint64_t dcerdp;    /* 0x18 */
    volatile uint32_t dcctrl;    /* 0x20 */
    volatile uint32_t dcst;      /* 0x24 */
    volatile uint32_t dcportsc;  /* 0x28 */
    volatile uint32_t reserved1; /* 0x2C */
    volatile uint64_t dccp;      /* 0x30 */
    volatile uint32_t dcddi1;    /* 0x38 */
    volatile uint32_t dcddi2;    /* 0x3C */
} DBC_REGS;

typedef struct {
    uint64_t string0_desc_addr;
    uint64_t manufacturer_desc_addr;
    uint64_t product_desc_addr;
    uint64_t serial_desc_addr;
    uint32_t string_lengths;
    uint32_t reserved[7];
} DBC_INFO_CONTEXT;

typedef struct {
    uint32_t dw0;
    uint32_t dw1;
    uint64_t tr_dequeue_ptr;
    uint32_t dw4;
    uint32_t reserved[11];
} DBC_EP_CONTEXT;

/* Fixed 3 x 64 bytes = 192 bytes regardless of HCCPARAMS1.CSZ (xHCI 1.2 Sec 7.6.9) */
typedef struct {
    DBC_INFO_CONTEXT info;
    DBC_EP_CONTEXT   out_ep;
    DBC_EP_CONTEXT   in_ep;
} DBC_CONTEXT;

typedef struct {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} XHCI_TRB;

typedef struct {
    uint64_t ring_seg_base;
    uint32_t ring_seg_size;
    uint32_t reserved;
} DBC_ERST_ENTRY;
#pragma pack(pop)

_Static_assert(sizeof(DBC_REGS) == 64, "DBC_REGS size");
_Static_assert(sizeof(DBC_INFO_CONTEXT) == 64, "DBC_INFO_CONTEXT size");
_Static_assert(sizeof(DBC_EP_CONTEXT) == 64, "DBC_EP_CONTEXT size");
_Static_assert(sizeof(DBC_CONTEXT) == 192, "DBC_CONTEXT size");
_Static_assert(sizeof(XHCI_TRB) == 16, "XHCI_TRB size");
_Static_assert(sizeof(DBC_ERST_ENTRY) == 16, "DBC_ERST_ENTRY size");

#define XHCI_MAX_EXT_CAPS           32U

typedef struct {
    uint16_t segment;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
    uint8_t  has_dbc;
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t pci_cmd;
    uint8_t  caplength;
    uint16_t hciversion;
    uint32_t hcsparams1;
    uint32_t hccparams1;
    uint64_t bar0;
    uint32_t dbc_offset;
    uint32_t init_dcid;
    uint32_t init_dcctrl;
    uint32_t init_dcst;
    uint32_t init_dcportsc;
    uint8_t  ext_cap_count;
    uint8_t  ext_cap_ids[XHCI_MAX_EXT_CAPS];
    uint32_t ext_cap_offsets[XHCI_MAX_EXT_CAPS];
} XHCI_CONTROLLER_INFO;

/* Poll return flags */
#define DBC_POLL_NONE               0U
#define DBC_POLL_RX_DATA            (1U << 0)
#define DBC_POLL_STATE_CHANGED      (1U << 1)
#define DBC_POLL_CONNECTED          (1U << 2)
#define DBC_POLL_DISCONNECTED       (1U << 3)
#define DBC_POLL_PORT_EVENT         (1U << 4)

typedef struct {
    uint64_t          bar0;
    uint32_t          dbc_offset;
    volatile DBC_REGS *regs;

    uint8_t          *dma_va;
    uint64_t          dma_pa;
    uint32_t          dma_bytes;

    DBC_CONTEXT      *dbc_ctx;
    uint64_t          dbc_ctx_pa;
    DBC_ERST_ENTRY   *erst;
    uint64_t          erst_pa;
    XHCI_TRB         *ev_ring;
    uint64_t          ev_ring_pa;
    XHCI_TRB         *out_ring;
    uint64_t          out_ring_pa;
    XHCI_TRB         *in_ring;
    uint64_t          in_ring_pa;
    uint8_t          *out_bufs;
    uint64_t          out_bufs_pa;
    uint8_t          *in_bufs;
    uint64_t          in_bufs_pa;

    uint32_t          ev_idx;
    uint8_t           ev_ccs;
    uint32_t          out_enq;
    uint8_t           out_pcs;
    uint32_t          in_enq;
    uint8_t           in_pcs;
    uint8_t           in_next_buf;
    uint8_t           out_next_buf;
    uint8_t           in_busy[DBC_BUF_COUNT];
    uint8_t           out_trb_buf[DBC_TR_RING_TRBS];
    uint8_t           in_trb_buf[DBC_TR_RING_TRBS];

    uint8_t           initialized;
    uint8_t           configured;
    uint8_t           max_burst;
    uint32_t          last_dcctrl;
    uint32_t          last_dcst;
    uint32_t          last_dcportsc;
} XHCI_DBC_STATE;

void xhci_walk_ext_caps(uint64_t bar0, uint32_t hccparams1, XHCI_CONTROLLER_INFO *info);
int  xhci_dbc_init(XHCI_DBC_STATE *ctx, uint64_t bar0, uint32_t dbc_offset,
                   void *dma_pages, uint64_t dma_pa, uint32_t dma_bytes);
uint32_t xhci_dbc_poll(XHCI_DBC_STATE *ctx, uint8_t *rx_buf, uint32_t rx_cap, uint32_t *rx_len_out);
int  xhci_dbc_send(XHCI_DBC_STATE *ctx, const uint8_t *data, uint32_t len);
void xhci_dbc_stop(XHCI_DBC_STATE *ctx);

#endif /* OCHV_XHCI_DBC_H */
