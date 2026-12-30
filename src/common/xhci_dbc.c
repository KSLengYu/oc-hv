/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

#include <stddef.h>
#include <stdint.h>
#include "arch_x86.h"
#include "protocol.h"
#include "xhci_dbc.h"

extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);

/* Offsets within the 64KB DMA arena */
#define OFF_DBC_CTX     0x0000U
#define OFF_STR0        0x0100U
#define OFF_STR_MFG     0x0140U
#define OFF_STR_PROD    0x0180U
#define OFF_STR_SER     0x01C0U
#define OFF_ERST        0x0200U
#define OFF_EV_RING     0x1000U
#define OFF_OUT_RING    0x2000U
#define OFF_IN_RING     0x3000U
#define OFF_OUT_BUFS    0x4000U
#define OFF_IN_BUFS     0x8000U

static uint8_t write_usb_str_desc(uint8_t *dst, const char *ascii) {
    uint8_t len = 0;
    while (ascii[len] && len < 28) {
        dst[2 + len * 2] = (uint8_t)ascii[len];
        dst[2 + len * 2 + 1] = 0;
        len++;
    }
    uint8_t bLength = (uint8_t)(2 + len * 2);
    dst[0] = bLength;
    dst[1] = 0x03U; /* USB_DT_STRING */
    return bLength;
}

static void init_link_trb(XHCI_TRB *ring, uint64_t ring_pa) {
    ring[DBC_TR_USABLE_TRBS].parameter = ring_pa;
    ring[DBC_TR_USABLE_TRBS].status = 0;
    ring[DBC_TR_USABLE_TRBS].control = (TRB_TYPE_LINK << XHCI_TRB_TYPE_SHIFT) | XHCI_TRB_TC;
}

static void queue_out_buf(XHCI_DBC_STATE *ctx, uint8_t buf_idx) {
    uint32_t idx = ctx->out_enq;
    XHCI_TRB *trb = &ctx->out_ring[idx];
    uint64_t buf_pa = ctx->out_bufs_pa + (uint64_t)buf_idx * DBC_BUF_SIZE;

    ctx->out_trb_buf[idx] = buf_idx;
    trb->parameter = buf_pa;
    trb->status = DBC_BUF_SIZE;
    trb->control = (TRB_TYPE_NORMAL << XHCI_TRB_TYPE_SHIFT) |
                   XHCI_TRB_ISP | XHCI_TRB_IOC |
                   (uint32_t)(ctx->out_pcs ? 1U : 0U);

    idx++;
    if (idx >= DBC_TR_USABLE_TRBS) {
        XHCI_TRB *link = &ctx->out_ring[DBC_TR_USABLE_TRBS];
        link->parameter = ctx->out_ring_pa;
        link->status = 0;
        link->control = (TRB_TYPE_LINK << XHCI_TRB_TYPE_SHIFT) |
                        XHCI_TRB_TC | (uint32_t)(ctx->out_pcs ? 1U : 0U);
        ctx->out_pcs ^= 1U;
        idx = 0;
    }
    ctx->out_enq = idx;
}

static void reset_transfer_rings(XHCI_DBC_STATE *ctx) {
    memset(ctx->out_ring, 0, DBC_TR_RING_TRBS * sizeof(XHCI_TRB));
    memset(ctx->in_ring, 0, DBC_TR_RING_TRBS * sizeof(XHCI_TRB));
    init_link_trb(ctx->out_ring, ctx->out_ring_pa);
    init_link_trb(ctx->in_ring, ctx->in_ring_pa);
    ctx->out_enq = 0;
    ctx->out_pcs = 1;
    ctx->in_enq = 0;
    ctx->in_pcs = 1;
    ctx->in_next_buf = 0;
    ctx->out_next_buf = 0;
    memset(ctx->in_busy, 0, sizeof(ctx->in_busy));
    memset(ctx->out_trb_buf, 0, sizeof(ctx->out_trb_buf));
    memset(ctx->in_trb_buf, 0, sizeof(ctx->in_trb_buf));
}

static void prime_out_ring(XHCI_DBC_STATE *ctx) {
    for (uint8_t i = 0; i < DBC_BUF_COUNT; i++) {
        queue_out_buf(ctx, i);
    }
    mfence();
    ctx->regs->dcdb = DBC_DB_TARGET_OUT;
}

void xhci_walk_ext_caps(uint64_t bar0, uint32_t hccparams1, XHCI_CONTROLLER_INFO *info) {
    info->has_dbc = 0;
    info->dbc_offset = 0;
    info->ext_cap_count = 0;
    info->init_dcid = 0;
    info->init_dcctrl = 0;
    info->init_dcst = 0;
    info->init_dcportsc = 0;

    if (bar0 == 0) {
        return;
    }

    uint32_t xecp = (hccparams1 >> 16) & 0xFFFFU;
    if (xecp == 0) {
        return;
    }

    uint32_t offset = xecp << 2;
    for (int iter = 0; iter < 64 && offset >= 0x40U && offset <= 0xFFC0U; iter++) {
        volatile uint32_t *cap = (volatile uint32_t *)(uintptr_t)(bar0 + offset);
        uint32_t val = *cap;
        if (val == 0xFFFFFFFFU) {
            break;
        }
        uint8_t cap_id = (uint8_t)(val & 0xFFU);
        uint8_t next_dw = (uint8_t)((val >> 8) & 0xFFU);

        if (info->ext_cap_count < XHCI_MAX_EXT_CAPS) {
            info->ext_cap_ids[info->ext_cap_count] = cap_id;
            info->ext_cap_offsets[info->ext_cap_count] = offset;
            info->ext_cap_count++;
        }

        if (cap_id == XHCI_EXT_CAP_DBC && !info->has_dbc) {
            volatile DBC_REGS *regs = (volatile DBC_REGS *)(uintptr_t)(bar0 + offset);
            info->has_dbc = 1;
            info->dbc_offset = offset;
            info->init_dcid = regs->dcid;
            info->init_dcctrl = regs->dcctrl;
            info->init_dcst = regs->dcst;
            info->init_dcportsc = regs->dcportsc;
        }

        if (next_dw == 0) {
            break;
        }
        uint32_t delta = (uint32_t)next_dw << 2;
        if (offset + delta <= offset || offset + delta > 0xFFC0U) {
            break;
        }
        offset += delta;
    }
}

int xhci_dbc_init(XHCI_DBC_STATE *ctx, uint64_t bar0, uint32_t dbc_offset,
                  void *dma_pages, uint64_t dma_pa, uint32_t dma_bytes) {
    if (!ctx || !bar0 || !dbc_offset || !dma_pages || dma_bytes < DBC_DMA_MIN_BYTES) {
        return -1;
    }

    memset(ctx, 0, sizeof(*ctx));
    memset(dma_pages, 0, dma_bytes);

    ctx->bar0 = bar0;
    ctx->dbc_offset = dbc_offset;
    ctx->regs = (volatile DBC_REGS *)(uintptr_t)(bar0 + dbc_offset);
    ctx->dma_va = (uint8_t *)dma_pages;
    ctx->dma_pa = dma_pa;
    ctx->dma_bytes = dma_bytes;

    ctx->dbc_ctx = (DBC_CONTEXT *)(ctx->dma_va + OFF_DBC_CTX);
    ctx->dbc_ctx_pa = dma_pa + OFF_DBC_CTX;
    ctx->erst = (DBC_ERST_ENTRY *)(ctx->dma_va + OFF_ERST);
    ctx->erst_pa = dma_pa + OFF_ERST;
    ctx->ev_ring = (XHCI_TRB *)(ctx->dma_va + OFF_EV_RING);
    ctx->ev_ring_pa = dma_pa + OFF_EV_RING;
    ctx->out_ring = (XHCI_TRB *)(ctx->dma_va + OFF_OUT_RING);
    ctx->out_ring_pa = dma_pa + OFF_OUT_RING;
    ctx->in_ring = (XHCI_TRB *)(ctx->dma_va + OFF_IN_RING);
    ctx->in_ring_pa = dma_pa + OFF_IN_RING;
    ctx->out_bufs = ctx->dma_va + OFF_OUT_BUFS;
    ctx->out_bufs_pa = dma_pa + OFF_OUT_BUFS;
    ctx->in_bufs = ctx->dma_va + OFF_IN_BUFS;
    ctx->in_bufs_pa = dma_pa + OFF_IN_BUFS;

    /* Ensure DbC is disabled before reprogramming structures. */
    uint32_t ctrl = ctx->regs->dcctrl;
    if (ctrl & DBC_CTRL_DCE) {
        ctx->regs->dcctrl = ctrl & ~DBC_CTRL_DCE;
        mfence();
        for (int i = 0; i < 100000; i++) {
            if ((ctx->regs->dcctrl & DBC_CTRL_DCE) == 0) {
                break;
            }
            cpu_pause();
        }
    }

    ctx->max_burst = (uint8_t)((ctx->regs->dcctrl & DBC_CTRL_MBS_MASK) >> DBC_CTRL_MBS_SHIFT);

    /* USB String descriptors */
    uint8_t *str0 = ctx->dma_va + OFF_STR0;
    str0[0] = 4;
    str0[1] = 0x03U;
    str0[2] = 0x09U; /* LangID 0x0409 (en-US) */
    str0[3] = 0x04U;
    uint8_t l0 = 4;
    uint8_t lm = write_usb_str_desc(ctx->dma_va + OFF_STR_MFG, "OC-HV");
    uint8_t lp = write_usb_str_desc(ctx->dma_va + OFF_STR_PROD, "OC-HV DbC");
    uint8_t ls = write_usb_str_desc(ctx->dma_va + OFF_STR_SER, "255HX-01");

    ctx->dbc_ctx->info.string0_desc_addr = dma_pa + OFF_STR0;
    ctx->dbc_ctx->info.manufacturer_desc_addr = dma_pa + OFF_STR_MFG;
    ctx->dbc_ctx->info.product_desc_addr = dma_pa + OFF_STR_PROD;
    ctx->dbc_ctx->info.serial_desc_addr = dma_pa + OFF_STR_SER;
    ctx->dbc_ctx->info.string_lengths =
        (uint32_t)l0 | ((uint32_t)lm << 8) | ((uint32_t)lp << 16) | ((uint32_t)ls << 24);

    /* Endpoint contexts (fixed 64-byte layout per xHCI 1.2 Sec 7.6.9) */
    ctx->dbc_ctx->out_ep.dw1 =
        (3U << 1) | (DBC_EP_TYPE_BULK_OUT << 3) |
        ((uint32_t)ctx->max_burst << 8) | ((uint32_t)DBC_BUF_SIZE << 16);
    ctx->dbc_ctx->out_ep.tr_dequeue_ptr = ctx->out_ring_pa | 1ULL;
    ctx->dbc_ctx->out_ep.dw4 = DBC_BUF_SIZE;

    ctx->dbc_ctx->in_ep.dw1 =
        (3U << 1) | (DBC_EP_TYPE_BULK_IN << 3) |
        ((uint32_t)ctx->max_burst << 8) | ((uint32_t)DBC_BUF_SIZE << 16);
    ctx->dbc_ctx->in_ep.tr_dequeue_ptr = ctx->in_ring_pa | 1ULL;
    ctx->dbc_ctx->in_ep.dw4 = DBC_BUF_SIZE;

    /* Event Ring Segment Table */
    ctx->erst[0].ring_seg_base = ctx->ev_ring_pa;
    ctx->erst[0].ring_seg_size = DBC_EV_RING_TRBS;
    ctx->erst[0].reserved = 0;

    ctx->ev_idx = 0;
    ctx->ev_ccs = 1;
    reset_transfer_rings(ctx);

    mfence();

    /* Program DbC registers */
    ctx->regs->dcerstsz = 1U;
    ctx->regs->dcerstba = ctx->erst_pa;
    ctx->regs->dcerdp = ctx->ev_ring_pa;
    ctx->regs->dccp = ctx->dbc_ctx_pa;
    ctx->regs->dcddi1 = ((uint32_t)OCHV_USB_VID << 16) | 0x0001U;
    ctx->regs->dcddi2 = (0x0001U << 16) | (uint32_t)OCHV_USB_PID;
    mfence();

    /* Enable DbC + Link Status Events */
    ctx->regs->dcctrl = DBC_CTRL_DCE | DBC_CTRL_LSE;
    mfence();

    ctx->last_dcctrl = ctx->regs->dcctrl;
    ctx->last_dcst = ctx->regs->dcst;
    ctx->last_dcportsc = ctx->regs->dcportsc;
    ctx->initialized = 1;
    ctx->configured = 0;

    /* If already running (rare), prime immediately. */
    if (ctx->last_dcctrl & DBC_CTRL_DCR) {
        ctx->configured = 1;
        prime_out_ring(ctx);
    }

    return 0;
}

uint32_t xhci_dbc_poll(XHCI_DBC_STATE *ctx, uint8_t *rx_buf, uint32_t rx_cap, uint32_t *rx_len_out) {
    uint32_t events = DBC_POLL_NONE;
    if (rx_len_out) {
        *rx_len_out = 0;
    }
    if (!ctx || !ctx->initialized || !ctx->regs) {
        return DBC_POLL_NONE;
    }

    uint32_t dcctrl = ctx->regs->dcctrl;
    uint32_t dcst = ctx->regs->dcst;
    uint32_t dcportsc = ctx->regs->dcportsc;

    if (dcctrl != ctx->last_dcctrl || dcst != ctx->last_dcst || dcportsc != ctx->last_dcportsc) {
        events |= DBC_POLL_STATE_CHANGED;
        ctx->last_dcctrl = dcctrl;
        ctx->last_dcst = dcst;
        ctx->last_dcportsc = dcportsc;
    }

    /* Handle DbC Run Change (DRC) or state mismatch against ctx->configured */
    uint8_t running = (dcctrl & DBC_CTRL_DCR) ? 1U : 0U;
    if ((dcctrl & DBC_CTRL_DRC) || (running != ctx->configured)) {
        if (dcctrl & DBC_CTRL_DRC) {
            ctx->regs->dcctrl = (dcctrl & (DBC_CTRL_DCE | DBC_CTRL_LSE)) | DBC_CTRL_DRC;
        }
        uint32_t psc = ctx->regs->dcportsc;
        if (psc & DBC_PORTSC_W1C_MASK) {
            ctx->regs->dcportsc = psc & DBC_PORTSC_W1C_MASK;
        }
        if (running && !ctx->configured) {
            ctx->configured = 1;
            reset_transfer_rings(ctx);
            prime_out_ring(ctx);
            events |= DBC_POLL_CONNECTED;
        } else if (!running && ctx->configured) {
            ctx->configured = 0;
            reset_transfer_rings(ctx);
            events |= DBC_POLL_DISCONNECTED;
        }
    }

    /* Drain Event Ring */
    bool touched_ev = false;
    bool got_rx = false;
    for (int guard = 0; guard < (int)DBC_EV_RING_TRBS; guard++) {
        XHCI_TRB *ev = &ctx->ev_ring[ctx->ev_idx];
        uint32_t ctrl = ev->control;
        if ((ctrl & XHCI_TRB_CYCLE) != ctx->ev_ccs) {
            break;
        }
        touched_ev = true;
        uint32_t trb_type = (ctrl & XHCI_TRB_TYPE_MASK) >> XHCI_TRB_TYPE_SHIFT;

        if (trb_type == TRB_TYPE_PORT_STATUS_CHANGE) {
            uint32_t psc = ctx->regs->dcportsc;
            if (psc & DBC_PORTSC_W1C_MASK) {
                ctx->regs->dcportsc = psc & DBC_PORTSC_W1C_MASK;
            }
            events |= DBC_POLL_PORT_EVENT;
        } else if (trb_type == TRB_TYPE_TRANSFER_EVENT) {
            uint32_t cc = (ev->status >> 24) & 0xFFU;
            uint32_t residual = ev->status & 0x00FFFFFFU;
            uint32_t ep_id = (ctrl >> 16) & 0x1FU;
            uint64_t trb_pa = ev->parameter;

            if (ep_id == DBC_EP_ID_OUT && ctx->configured) {
                if (trb_pa >= ctx->out_ring_pa &&
                    trb_pa < ctx->out_ring_pa + DBC_TR_USABLE_TRBS * sizeof(XHCI_TRB) &&
                    ((trb_pa - ctx->out_ring_pa) % sizeof(XHCI_TRB)) == 0) {
                    uint32_t ring_idx = (uint32_t)((trb_pa - ctx->out_ring_pa) / sizeof(XHCI_TRB));
                    uint8_t buf_idx = ctx->out_trb_buf[ring_idx];
                    if (buf_idx < DBC_BUF_COUNT) {
                        if ((cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PACKET) &&
                            !got_rx && rx_buf && rx_len_out) {
                            uint32_t xfer_len = (residual <= DBC_BUF_SIZE) ? (DBC_BUF_SIZE - residual) : 0U;
                            if (xfer_len > 0) {
                                uint32_t copy_len = (xfer_len > rx_cap) ? rx_cap : xfer_len;
                                memcpy(rx_buf, ctx->out_bufs + (uint64_t)buf_idx * DBC_BUF_SIZE, copy_len);
                                *rx_len_out = copy_len;
                                got_rx = true;
                                events |= DBC_POLL_RX_DATA;
                            }
                        }
                        queue_out_buf(ctx, buf_idx);
                        mfence();
                        ctx->regs->dcdb = DBC_DB_TARGET_OUT;
                    }
                }
            } else if (ep_id == DBC_EP_ID_IN) {
                if (trb_pa >= ctx->in_ring_pa &&
                    trb_pa < ctx->in_ring_pa + DBC_TR_USABLE_TRBS * sizeof(XHCI_TRB) &&
                    ((trb_pa - ctx->in_ring_pa) % sizeof(XHCI_TRB)) == 0) {
                    uint32_t ring_idx = (uint32_t)((trb_pa - ctx->in_ring_pa) / sizeof(XHCI_TRB));
                    uint8_t buf_idx = ctx->in_trb_buf[ring_idx];
                    if (buf_idx < DBC_BUF_COUNT) {
                        ctx->in_busy[buf_idx] = 0;
                    }
                }
            }
        }

        ctx->ev_idx++;
        if (ctx->ev_idx >= DBC_EV_RING_TRBS) {
            ctx->ev_idx = 0;
            ctx->ev_ccs ^= 1U;
        }
        /* Stop after delivering one RX frame so caller processes it before overwrite. */
        if (got_rx) {
            break;
        }
    }

    if (touched_ev) {
        uint64_t erdp = ctx->ev_ring_pa + (uint64_t)ctx->ev_idx * sizeof(XHCI_TRB);
        ctx->regs->dcerdp = erdp | DBC_ERDP_EHB;
        mfence();
    }

    return events;
}

int xhci_dbc_send(XHCI_DBC_STATE *ctx, const uint8_t *data, uint32_t len) {
    if (!ctx || !ctx->initialized || !ctx->configured || !data || len == 0) {
        return -1;
    }
    if (len > DBC_BUF_SIZE) {
        return -2;
    }

    int chosen = -1;
    for (uint8_t i = 0; i < DBC_BUF_COUNT; i++) {
        uint8_t idx = (uint8_t)((ctx->in_next_buf + i) % DBC_BUF_COUNT);
        if (!ctx->in_busy[idx]) {
            chosen = idx;
            ctx->in_next_buf = (uint8_t)((idx + 1U) % DBC_BUF_COUNT);
            break;
        }
    }
    if (chosen < 0) {
        return -3;
    }

    uint8_t *buf = ctx->in_bufs + (uint64_t)chosen * DBC_BUF_SIZE;
    uint64_t buf_pa = ctx->in_bufs_pa + (uint64_t)chosen * DBC_BUF_SIZE;
    memcpy(buf, data, len);
    ctx->in_busy[chosen] = 1;

    uint32_t idx = ctx->in_enq;
    XHCI_TRB *trb = &ctx->in_ring[idx];
    ctx->in_trb_buf[idx] = (uint8_t)chosen;
    trb->parameter = buf_pa;
    trb->status = len;
    trb->control = (TRB_TYPE_NORMAL << XHCI_TRB_TYPE_SHIFT) |
                   XHCI_TRB_IOC |
                   (uint32_t)(ctx->in_pcs ? 1U : 0U);

    idx++;
    if (idx >= DBC_TR_USABLE_TRBS) {
        XHCI_TRB *link = &ctx->in_ring[DBC_TR_USABLE_TRBS];
        link->parameter = ctx->in_ring_pa;
        link->status = 0;
        link->control = (TRB_TYPE_LINK << XHCI_TRB_TYPE_SHIFT) |
                        XHCI_TRB_TC | (uint32_t)(ctx->in_pcs ? 1U : 0U);
        ctx->in_pcs ^= 1U;
        idx = 0;
    }
    ctx->in_enq = idx;

    mfence();
    ctx->regs->dcdb = DBC_DB_TARGET_IN;
    return 0;
}

void xhci_dbc_stop(XHCI_DBC_STATE *ctx) {
    if (!ctx || !ctx->initialized || !ctx->regs) {
        return;
    }
    uint32_t ctrl = ctx->regs->dcctrl;
    ctx->regs->dcctrl = ctrl & ~DBC_CTRL_DCE;
    mfence();
    for (int i = 0; i < 100000; i++) {
        if ((ctx->regs->dcctrl & DBC_CTRL_DCE) == 0) {
            break;
        }
        cpu_pause();
    }
    ctx->regs->dcerstsz = 0;
    ctx->regs->dcerstba = 0;
    ctx->regs->dcerdp = 0;
    ctx->regs->dccp = 0;
    mfence();
    ctx->configured = 0;
    ctx->initialized = 0;
}
