/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2022 Bjoern A. Zeeb
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/systm.h>

#include <asm/barrier.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/mhi.h>
#include <linux/time.h>
#include <linux/workqueue.h>

/*
 * Qualcomm MHI (Modem Host Interface) host transport for LinuxKPI.
 *
 * Scope:
 *   Implements two-stage BHI/BHIe firmware download (PBL -> SBL -> AMSS),
 *   MMIO context/ring initialization, M0/M1/M2 power-state transitions,
 *   synchronous MHI command execution, and the IPCR control channel pair
 *   used by QRTR/QMI (see linux_qmi.c).  Qualcomm wireless drivers (ath11k,
 *   ath12k) only carry QRTR control traffic over MHI and use PCIe Copy
 *   Engines directly for WMI/HTT/data, so a full Linux mhi_bus device/driver
 *   matching layer is intentionally omitted.
 *
 * Locking:
 *   - priv->cmd_lock (sx): serializes synchronous MHI commands.
 *   - priv->cmd_stat_lock (mtx): synchronizes pending command completion
 *     matching between mhi_send_cmd() and mhi_process_er_work().
 *     Lock order: cmd_lock -> cmd_stat_lock.
 *   - ch->lock (mtx): protects channel ring indices and ch->started.
 *   - priv->wake_lock (mtx, leaf): serializes MHI_DEV_WAKE_DB 64-bit doorbell
 *     writes and priv->wake_cnt reference counting.
 *     Lock order: {cmd_lock, ch->lock} -> wake_lock.
 *   - priv->wq (ordered workqueue): serializes event ring processing and
 *     per-channel RX fragment reassembly.
 */

static MALLOC_DEFINE(M_LKPIMHI, "lkpimhi", "LinuxKPI MHI compat");

/* MHI MMIO register offsets */
#define	MHIVER				0x08
#define	MHICFG				0x10
#define	CHDBOFF				0x18
#define	ERDBOFF				0x20
#define	BHI_OFFSET			0x28
#define	BHIE_OFFSET			0x2c
#define	MHICTRL				0x38
#define	MHISTATUS			0x48
#define	CCABAP_LOWER			0x58
#define	CCABAP_HIGHER			0x5c
#define	ECABAP_LOWER			0x60
#define	ECABAP_HIGHER			0x64
#define	CRCBAP_LOWER			0x68
#define	CRCBAP_HIGHER			0x6c
#define	CRDB_LOWER			0x70
#define	CRDB_HIGHER			0x74
#define	MHICTRLBASE_LOWER		0x80
#define	MHICTRLBASE_HIGHER		0x84
#define	MHICTRLLIMIT_LOWER		0x88
#define	MHICTRLLIMIT_HIGHER		0x8c
#define	MHIDATABASE_LOWER		0x98
#define	MHIDATABASE_HIGHER		0x9c
#define	MHIDATALIMIT_LOWER		0xa0
#define	MHIDATALIMIT_HIGHER		0xa4
#define	MHI_MMIO_MIN_LEN		(MHIDATALIMIT_HIGHER + 4)

#define	MHICTRL_RESET_MASK		0x00000002u
#define	MHICTRL_MHISTATE_SHIFT		8
#define	MHICTRL_MHISTATE_MASK		0x0000ff00u

#define	MHISTATUS_READY_MASK		0x00000001u
#define	MHISTATUS_SYSERR_MASK		0x00000004u
#define	MHISTATUS_MHISTATE_SHIFT	8
#define	MHISTATUS_MHISTATE_MASK		0x0000ff00u

/* MHI states */
#define	MHI_STATE_READY			0x1
#define	MHI_STATE_M0			0x2
#define	MHI_STATE_M1			0x3
#define	MHI_STATE_M2			0x4
#define	MHI_STATE_M3			0x5
#define	MHI_STATE_SYS_ERR		0xff

/* Execution environments (BHI_EXECENV) */
#define	MHI_EE_PBL			0x0
#define	MHI_EE_SBL			0x1
#define	MHI_EE_AMSS			0x2
#define	MHI_EE_RDDM			0x3
#define	MHI_EE_WFW			0x4

/* BHI register offsets (relative to BHI_OFFSET) */
#define	BHI_IMGADDR_LOW			0x08
#define	BHI_IMGADDR_HIGH		0x0c
#define	BHI_IMGSIZE			0x10
#define	BHI_IMGTXDB			0x18
#define	BHI_INTVEC			0x20
#define	BHI_EXECENV			0x28
#define	BHI_STATUS			0x2c
#define	BHI_ERRCODE			0x30
#define	BHI_ERRDBG1			0x34
#define	BHI_ERRDBG2			0x38
#define	BHI_ERRDBG3			0x3c
#define	BHI_MMIO_LEN			(BHI_ERRDBG3 + 4)

#define	BHI_STATUS_SHIFT		30
#define	BHI_STATUS_SUCCESS		2
#define	BHI_STATUS_ERROR		3

/* BHIe register offsets (relative to BHIE_OFFSET) */
#define	BHIE_TXVECADDR_LOW_OFFS		0x2c
#define	BHIE_TXVECADDR_HIGH_OFFS	0x30
#define	BHIE_TXVECSIZE_OFFS		0x34
#define	BHIE_TXVECDB_OFFS		0x3c
#define	BHIE_TXVECSTATUS_OFFS		0x44
#define	BHIE_RXVECADDR_LOW_OFFS		0x60
#define	BHIE_RXVECADDR_HIGH_OFFS	0x64
#define	BHIE_RXVECSIZE_OFFS		0x68
#define	BHIE_RXVECDB_OFFS		0x70
#define	BHIE_RXVECSTATUS_OFFS		0x78
#define	BHIE_MMIO_LEN			(BHIE_RXVECSTATUS_OFFS + 4)

#define	BHIE_TXVECSTATUS_SHIFT		30
#define	BHIE_TXVECSTATUS_MASK		0x03u
#define	BHIE_TXVECSTATUS_COMPLETE	2
#define	BHIE_TXVECSTATUS_ERROR		3

/* MHI channel/event types and packet types */
#define	MHI_CH_STATE_ENABLED		1
#define	MHI_CH_TYPE_OUTBOUND		1
#define	MHI_CH_TYPE_INBOUND		2
#define	MHI_ER_TYPE_VALID		1

#define	MHI_PKT_TYPE_TRANSFER		2
#define	MHI_PKT_TYPE_START_CHAN_CMD	18
#define	MHI_PKT_TYPE_STATE_CHANGE_EVENT	32
#define	MHI_PKT_TYPE_CMD_COMP_EVENT	33
#define	MHI_PKT_TYPE_TX_EVENT		34
#define	MHI_PKT_TYPE_EE_EVENT		64

#define	MHI_TRE_DATA_IEOT		(1u << 9)
#define	MHI_EV_CC_SUCCESS		1
#define	MHI_EV_CC_EOT			2
#define	MHI_EV_CC_OVERFLOW		3
#define	MHI_EV_CC_EOB			4

#define	MHI_CMD_RING_ELEMS		128
#define	MHI_DEFAULT_BUF_LEN		8192
#define	MHI_DEV_WAKE_DB			127

/* MHI hardware context & ring descriptor structures (little-endian) */
struct mhi_chan_ctxt {
	uint32_t	chcfg;
	uint32_t	chtype;
	uint32_t	erindex;
	uint64_t	rbase;
	uint64_t	rlen;
	uint64_t	rp;
	uint64_t	wp;
} __packed;
CTASSERT(sizeof(struct mhi_chan_ctxt) == 44);

struct mhi_event_ctxt {
	uint32_t	intmod;
	uint32_t	ertype;
	uint32_t	msivec;
	uint64_t	rbase;
	uint64_t	rlen;
	uint64_t	rp;
	uint64_t	wp;
} __packed;
CTASSERT(sizeof(struct mhi_event_ctxt) == 44);

struct mhi_cmd_ctxt {
	uint32_t	reserved0[3];
	uint64_t	rbase;
	uint64_t	rlen;
	uint64_t	rp;
	uint64_t	wp;
} __packed;
CTASSERT(sizeof(struct mhi_cmd_ctxt) == 44);

struct mhi_ring_element {
	uint64_t	ptr;
	uint32_t	dword[2];
} __packed;
CTASSERT(sizeof(struct mhi_ring_element) == 16);

struct bhi_vec_entry {
	uint64_t	dma_addr;
	uint64_t	size;
} __packed;
CTASSERT(sizeof(struct bhi_vec_entry) == 16);

struct lkpi_mhi_buf {
	void		*vaddr;
	dma_addr_t	dma_addr;
	size_t		len;
};

struct lkpi_mhi_ring {
	struct mhi_ring_element	*base;
	dma_addr_t		dma_base;
	size_t			len;
	uint32_t		nelem;
	uint32_t		rp_idx;
	uint32_t		wp_idx;
	uint32_t		db_off;
};

struct lkpi_mhi_chan {
	struct lkpi_mhi_ring	ring;
	struct lkpi_mhi_buf	*bufs;
	size_t			buf_len;
	uint32_t		num;
	uint32_t		er_idx;
	uint32_t		chcfg;
	int			dir;
	bool			started;
	struct mtx		lock;
};

struct lkpi_mhi_er {
	struct lkpi_mhi_ring	ring;
	struct mhi_controller	*mhi_ctrl;
	struct work_struct	work;
	struct mtx		lock;
	uint32_t		idx;
	uint32_t		intmod;
	int			irq_idx;
	bool			hw_ev;
};

struct lkpi_bhie_vec {
	struct bhi_vec_entry	*tbl;
	dma_addr_t		tbl_dma;
	size_t			tbl_sz;
	struct lkpi_mhi_buf	*segs;
	size_t			nsegs;
};

struct lkpi_mhi_priv {
	struct mhi_controller		*mhi_ctrl;
	const struct mhi_controller_config *cfg;
	struct mhi_device		mhi_dev;

	uint32_t			chdb_off;
	uint32_t			erdb_off;
	uint32_t			bhi_off;
	uint32_t			bhie_off;

	/* Context arrays */
	struct mhi_chan_ctxt		*chan_ctxt;
	dma_addr_t			chan_ctxt_dma;
	size_t				chan_ctxt_sz;

	struct mhi_event_ctxt		*er_ctxt;
	dma_addr_t			er_ctxt_dma;
	size_t				er_ctxt_sz;

	struct mhi_cmd_ctxt		*cmd_ctxt;
	dma_addr_t			cmd_ctxt_dma;

	/* Rings */
	struct lkpi_mhi_ring		cmd_ring;
	struct sx			cmd_lock;
	struct mtx			cmd_stat_lock;
	struct completion		cmd_comp;
	dma_addr_t			cmd_pending_dma;
	uint32_t			cmd_status;
	bool				cmd_waiting;

	struct lkpi_mhi_er		*ers;
	uint8_t				num_ers;

	struct lkpi_mhi_chan		*chans;
	int				num_chans;
	struct lkpi_mhi_chan		*ipcr_tx;
	struct lkpi_mhi_chan		*ipcr_rx;

	/* Firmware & RDDM DMA buffers */
	void				*sbl_buf;
	dma_addr_t			sbl_dma;
	size_t				sbl_sz;
	struct lkpi_bhie_vec		fbc_img;
	struct lkpi_bhie_vec		rddm_img;

	struct mtx			wake_lock;
	int32_t				wake_cnt;
	bool				wake_set;

	struct workqueue_struct		*wq;
	struct work_struct		bhi_work;
	uint32_t			last_ee;
	bool				syserr_notified;
	bool				irqs_requested;
	bool				prepared;
	bool				active;
	bool				powered_up;
};

static const struct lkpi_mhi_ipcr_ops *lkpi_mhi_ipcr_ops;

static inline uint32_t
mhi_read_reg(struct mhi_controller *mhi_ctrl, uint32_t off)
{
	uint32_t val;

	val = 0;
	mhi_ctrl->read_reg(mhi_ctrl, (char *)mhi_ctrl->regs + off, &val);
	return (val);
}

static inline void
mhi_write_reg(struct mhi_controller *mhi_ctrl, uint32_t off, uint32_t val)
{
	mhi_ctrl->write_reg(mhi_ctrl, (char *)mhi_ctrl->regs + off, val);
}

static inline void
mhi_write_reg64(struct mhi_controller *mhi_ctrl, uint32_t low_off, uint64_t val)
{
	mhi_write_reg(mhi_ctrl, low_off + 4, upper_32_bits(val));
	mhi_write_reg(mhi_ctrl, low_off, lower_32_bits(val));
}

/*
 * Write a 64-bit MHI doorbell register.  In MHI hardware, writing the lower
 * 32-bit half (off + 0) latches the full 64-bit value and rings the doorbell,
 * so the upper 32 bits (off + 4) must always be written first.
 */
static inline void
mhi_write_db(struct mhi_controller *mhi_ctrl, uint32_t off, uint64_t val)
{
	mhi_write_reg(mhi_ctrl, off + 4, upper_32_bits(val));
	mhi_write_reg(mhi_ctrl, off, lower_32_bits(val));
}

/*
 * Validate a sub-block offset read from the MHI MMIO header (CHDBOFF, ERDBOFF,
 * BHI_OFFSET, BHIE_OFFSET).  Offset 0 indicates an unimplemented sub-block (and
 * overlaps the fixed MHI header at offset 0), while 0xffffffffu indicates a
 * failed PCIe MMIO read (e.g. link down or master abort).
 */
static bool
mhi_reg_range_valid(struct mhi_controller *mhi_ctrl, uint32_t off, size_t len)
{
	if (off == 0 || off == 0xffffffffu)
		return (false);
	if (off > mhi_ctrl->reg_len || len > mhi_ctrl->reg_len - off)
		return (false);
	return (true);
}

static uint32_t
mhi_get_ee(struct lkpi_mhi_priv *priv)
{
	return (mhi_read_reg(priv->mhi_ctrl, priv->bhi_off + BHI_EXECENV));
}

static uint32_t
mhi_get_state(struct lkpi_mhi_priv *priv)
{
	uint32_t status;

	status = mhi_read_reg(priv->mhi_ctrl, MHISTATUS);
	return ((status & MHISTATUS_MHISTATE_MASK) >> MHISTATUS_MHISTATE_SHIFT);
}

static void
mhi_set_state(struct mhi_controller *mhi_ctrl, uint32_t state)
{
	uint32_t val;

	val = mhi_read_reg(mhi_ctrl, MHICTRL);
	val &= ~MHICTRL_MHISTATE_MASK;
	val |= (state << MHICTRL_MHISTATE_SHIFT) & MHICTRL_MHISTATE_MASK;
	mhi_write_reg(mhi_ctrl, MHICTRL, val);
}

static int
mhi_wait_state(struct lkpi_mhi_priv *priv, uint32_t target, uint32_t timeout_ms)
{
	uint64_t timeout_us;
	uint32_t state;

	timeout_us = (uint64_t)timeout_ms * USEC_PER_MSEC;
	return (read_poll_timeout(mhi_get_state, state, state == target,
	    10 * USEC_PER_MSEC, timeout_us, false, priv));
}

static void
mhi_wake_set_db_locked(struct lkpi_mhi_priv *priv, bool assert, bool force)
{
	mtx_assert(&priv->wake_lock, MA_OWNED);
	if (!force && priv->wake_set == assert)
		return;
	priv->wake_set = assert;
	mhi_write_db(priv->mhi_ctrl,
	    priv->chdb_off + 8 * MHI_DEV_WAKE_DB, assert ? 1 : 0);
}

/*
 * Track host wake references and assert MHI_DEV_WAKE_DB only on a
 * deasserted -> asserted transition.  This transport keeps the device awake in
 * M0 across active sessions (wake is only dropped on M1 -> M2 when wake_cnt is
 * 0, on M3 suspend, or on power-down), avoiding redundant doorbell writes on
 * every ath11k PCI register access.
 */
static bool
mhi_wake_get(struct lkpi_mhi_priv *priv)
{
	bool was_set;

	mtx_lock(&priv->wake_lock);
	was_set = priv->wake_set;
	priv->wake_cnt++;
	mhi_wake_set_db_locked(priv, true, false);
	mtx_unlock(&priv->wake_lock);
	return (was_set);
}

static void
mhi_wake_put(struct lkpi_mhi_priv *priv)
{
	mtx_lock(&priv->wake_lock);
	if (priv->wake_cnt > 0)
		priv->wake_cnt--;
	mtx_unlock(&priv->wake_lock);
}

static struct lkpi_mhi_chan *
mhi_find_chan(struct lkpi_mhi_priv *priv, uint32_t chid)
{
	int i;

	for (i = 0; i < priv->num_chans; i++) {
		if (priv->chans[i].num == chid)
			return (&priv->chans[i]);
	}
	return (NULL);
}

static bool
mhi_ring_ptr_to_idx(const struct lkpi_mhi_ring *ring, uint64_t ptr,
    uint32_t *idxp)
{
	uint64_t base, off;

	base = (uint64_t)ring->dma_base;
	if (ptr < base)
		return (false);
	off = ptr - base;
	if (off >= ring->len || off % sizeof(struct mhi_ring_element) != 0)
		return (false);
	*idxp = (uint32_t)(off / sizeof(struct mhi_ring_element));
	return (true);
}

static bool
mhi_ring_idx_in_flight(const struct lkpi_mhi_ring *ring, uint32_t idx)
{
	if (ring->rp_idx == ring->wp_idx)
		return (false);
	if (ring->rp_idx < ring->wp_idx)
		return (idx >= ring->rp_idx && idx < ring->wp_idx);
	return (idx >= ring->rp_idx || idx < ring->wp_idx);
}

static void
mhi_queue_rx_buf(struct lkpi_mhi_priv *priv, struct lkpi_mhi_chan *ch)
{
	struct mhi_ring_element *tre;
	struct lkpi_mhi_buf *buf;
	uint32_t next_idx, slot;
	uint64_t wp;

	slot = ch->ring.wp_idx;
	next_idx = (slot + 1) % ch->ring.nelem;
	if (next_idx == ch->ring.rp_idx)
		return;

	buf = &ch->bufs[slot];
	tre = &ch->ring.base[slot];
	tre->ptr = htole64((uint64_t)buf->dma_addr);
	tre->dword[0] = htole32((uint32_t)(buf->len & 0xffffu));
	tre->dword[1] = htole32((MHI_PKT_TYPE_TRANSFER << 16) |
	    MHI_TRE_DATA_IEOT);

	ch->ring.wp_idx = next_idx;
	wp = (uint64_t)ch->ring.dma_base + (uint64_t)next_idx * sizeof(*tre);
	dma_wmb();
	priv->chan_ctxt[ch->num].wp = htole64(wp);
	mhi_wake_get(priv);
	mhi_write_db(priv->mhi_ctrl, ch->ring.db_off, wp);
	mhi_wake_put(priv);
}

static void
mhi_process_tx_event(struct lkpi_mhi_priv *priv, uint64_t ere_ptr,
    uint8_t chid, uint8_t cc, uint16_t len)
{
	const struct lkpi_mhi_ipcr_ops *ops;
	struct lkpi_mhi_chan *ch;
	uint32_t tre_idx;
	bool valid_idx;

	ch = mhi_find_chan(priv, chid);
	if (ch == NULL || !mhi_ring_ptr_to_idx(&ch->ring, ere_ptr, &tre_idx))
		return;

	if (ch->dir == DMA_FROM_DEVICE) {
		mtx_lock(&ch->lock);
		valid_idx = (tre_idx == ch->ring.rp_idx);
		mtx_unlock(&ch->lock);
		if (!valid_idx)
			return;
		/*
		 * Only deliver complete packets (MHI_EV_CC_EOT).  Drop
		 * MHI_EV_CC_OVERFLOW and error completions, matching Linux's
		 * mhi_process_data_event() + qcom_mhi_qrtr_dl_callback().
		 */
		if (cc == MHI_EV_CC_EOT && len > 0 &&
		    len <= ch->bufs[tre_idx].len) {
			dma_rmb();
			ops = smp_load_acquire(&lkpi_mhi_ipcr_ops);
			if (ops != NULL && ops->on_rx != NULL)
				ops->on_rx(priv->mhi_ctrl,
				    ch->bufs[tre_idx].vaddr, len);
		}
		mtx_lock(&ch->lock);
		ch->ring.rp_idx = (tre_idx + 1) % ch->ring.nelem;
		if (ch->started)
			mhi_queue_rx_buf(priv, ch);
		mtx_unlock(&ch->lock);
	} else {
		mtx_lock(&ch->lock);
		if (mhi_ring_idx_in_flight(&ch->ring, tre_idx))
			ch->ring.rp_idx = (tre_idx + 1) % ch->ring.nelem;
		mtx_unlock(&ch->lock);
	}
}

static void
mhi_ring_er_db(struct lkpi_mhi_priv *priv, struct lkpi_mhi_er *er)
{
	uint64_t wp;

	mtx_lock(&er->lock);
	wp = (uint64_t)er->ring.dma_base +
	    (uint64_t)er->ring.wp_idx * sizeof(struct mhi_ring_element);
	priv->er_ctxt[er->idx].wp = htole64(wp);
	mhi_write_db(priv->mhi_ctrl, er->ring.db_off, wp);
	mtx_unlock(&er->lock);
}

/*
 * Process pending events on an MHI event ring.
 *
 * Note on MHI event ring pointer ownership: unlike command and transfer rings
 * (where the host advances WP and the device advances RP), on event rings the
 * *device* consumes free descriptors at ectxt->rp and advances ectxt->rp as it
 * writes events, while the *host* advances ectxt->wp (initialized to
 * nelem - 1) to recycle processed descriptors back to the device.
 */
static void
mhi_process_er_work(struct work_struct *work)
{
	struct lkpi_mhi_er *er;
	struct lkpi_mhi_priv *priv;
	struct mhi_event_ctxt *ectxt;
	struct mhi_ring_element *ere;
	uint64_t dev_rp, ere_ptr;
	uint32_t budget, cmd_idx, count, dev_rp_idx, dw0, dw1, total;
	uint8_t code, type;
	bool bad_rp;

	er = container_of(work, struct lkpi_mhi_er, work);
	priv = er->mhi_ctrl->lkpi_priv;
	if (priv == NULL || !priv->prepared || !priv->active)
		return;

	ectxt = &priv->er_ctxt[er->idx];
	dev_rp = le64toh(ectxt->rp);
	if (!mhi_ring_ptr_to_idx(&er->ring, dev_rp, &dev_rp_idx))
		return;
	budget = er->ring.nelem * 4;
	count = 0;
	total = 0;
	bad_rp = false;

	while (er->ring.rp_idx != dev_rp_idx && priv->active &&
	    total < budget) {
		ere = &er->ring.base[er->ring.rp_idx];
		dma_rmb();
		ere_ptr = le64toh(ere->ptr);
		dw0 = le32toh(ere->dword[0]);
		dw1 = le32toh(ere->dword[1]);
		type = dw1 >> 16;
		code = dw0 >> 24;

		switch (type) {
		case MHI_PKT_TYPE_CMD_COMP_EVENT:
			if (mhi_ring_ptr_to_idx(&priv->cmd_ring, ere_ptr,
			    &cmd_idx)) {
				mtx_lock(&priv->cmd_stat_lock);
				priv->cmd_ring.rp_idx = (cmd_idx + 1) %
				    priv->cmd_ring.nelem;
				if (priv->cmd_waiting &&
				    ere_ptr == (uint64_t)priv->cmd_pending_dma) {
					priv->cmd_status = code;
					priv->cmd_waiting = false;
					complete(&priv->cmd_comp);
				}
				mtx_unlock(&priv->cmd_stat_lock);
			}
			break;

		case MHI_PKT_TYPE_STATE_CHANGE_EVENT:
			if (code == MHI_STATE_M1) {
				/*
				 * Acknowledge M1 -> M2.  Only drop the wake
				 * doorbell if no host caller currently holds a
				 * wake reference; otherwise keep wake asserted
				 * so the device immediately returns to M0.
				 */
				mtx_lock(&priv->wake_lock);
				mhi_set_state(priv->mhi_ctrl, MHI_STATE_M2);
				mhi_wake_set_db_locked(priv,
				    priv->wake_cnt != 0, true);
				mtx_unlock(&priv->wake_lock);
			} else if (code == MHI_STATE_M0) {
				mtx_lock(&priv->wake_lock);
				mhi_wake_set_db_locked(priv, true, true);
				mtx_unlock(&priv->wake_lock);
			} else if (code == MHI_STATE_SYS_ERR &&
			    !priv->syserr_notified) {
				priv->syserr_notified = true;
				printf("linuxkpi_mhi: "
				    "MHI_STATE_SYS_ERR event\n");
				if (priv->mhi_ctrl->status_cb != NULL)
					priv->mhi_ctrl->status_cb(
					    priv->mhi_ctrl, MHI_CB_SYS_ERROR);
			}
			break;

		case MHI_PKT_TYPE_EE_EVENT:
			if (code == MHI_EE_RDDM &&
			    priv->last_ee != MHI_EE_RDDM) {
				priv->last_ee = code;
				if (priv->mhi_ctrl->status_cb != NULL)
					priv->mhi_ctrl->status_cb(
					    priv->mhi_ctrl, MHI_CB_EE_RDDM);
			}
			break;

		case MHI_PKT_TYPE_TX_EVENT:
			mhi_process_tx_event(priv, ere_ptr, dw1 >> 24, code,
			    dw0);
			break;

		default:
			break;
		}

		er->ring.rp_idx = (er->ring.rp_idx + 1) % er->ring.nelem;
		mtx_lock(&er->lock);
		er->ring.wp_idx = (er->ring.wp_idx + 1) % er->ring.nelem;
		mtx_unlock(&er->lock);
		count++;
		total++;

		if (count >= er->ring.nelem / 2) {
			mhi_ring_er_db(priv, er);
			count = 0;
		}

		dev_rp = le64toh(ectxt->rp);
		if (!mhi_ring_ptr_to_idx(&er->ring, dev_rp, &dev_rp_idx)) {
			bad_rp = true;
			break;
		}
	}

	if (count > 0)
		mhi_ring_er_db(priv, er);
	if (!bad_rp && er->ring.rp_idx != dev_rp_idx && priv->active &&
	    priv->wq != NULL)
		queue_work(priv->wq, &er->work);
}

/*
 * Check BHI execution environment and MHISTATUS transitions signaled on MHI
 * vector 0 (notably firmware crash entry into MHI_EE_RDDM or SYS_ERR when
 * DMA event rings have halted).
 */
static void
mhi_bhi_work(struct work_struct *work)
{
	struct lkpi_mhi_priv *priv;
	struct mhi_controller *mhi_ctrl;
	uint32_t ee, state, status;

	priv = container_of(work, struct lkpi_mhi_priv, bhi_work);
	if (!priv->prepared || !priv->active)
		return;

	mhi_ctrl = priv->mhi_ctrl;
	ee = mhi_get_ee(priv);
	status = mhi_read_reg(mhi_ctrl, MHISTATUS);
	if (ee == 0xffffffffu || status == 0xffffffffu)
		return;

	if (ee == MHI_EE_RDDM && priv->last_ee != MHI_EE_RDDM) {
		priv->last_ee = ee;
		if (mhi_ctrl->status_cb != NULL)
			mhi_ctrl->status_cb(mhi_ctrl, MHI_CB_EE_RDDM);
	}
	state = (status & MHISTATUS_MHISTATE_MASK) >> MHISTATUS_MHISTATE_SHIFT;
	if (!priv->syserr_notified &&
	    ((status & MHISTATUS_SYSERR_MASK) != 0 ||
	    state == MHI_STATE_SYS_ERR)) {
		priv->syserr_notified = true;
		if (mhi_ctrl->status_cb != NULL)
			mhi_ctrl->status_cb(mhi_ctrl, MHI_CB_SYS_ERROR);
	}
}

static irqreturn_t
mhi_bhi_irq_handler(int irq __unused, void *data)
{
	struct lkpi_mhi_priv *priv;

	priv = data;
	if (priv != NULL && priv->active && priv->wq != NULL)
		queue_work(priv->wq, &priv->bhi_work);
	return (IRQ_HANDLED);
}

static irqreturn_t
mhi_er_irq_handler(int irq __unused, void *data)
{
	struct lkpi_mhi_er *er;
	struct lkpi_mhi_priv *priv;

	er = data;
	priv = er->mhi_ctrl->lkpi_priv;
	if (priv != NULL && priv->active && priv->wq != NULL)
		queue_work(priv->wq, &er->work);
	return (IRQ_HANDLED);
}

static int
mhi_send_cmd(struct lkpi_mhi_priv *priv, uint32_t chid, uint32_t cmd_type)
{
	struct mhi_ring_element *cre;
	dma_addr_t cmd_dma;
	uint64_t wp;
	unsigned long timeout;
	uint32_t idx, next_idx, status;
	int ret;

	sx_xlock(&priv->cmd_lock);
	mtx_lock(&priv->cmd_stat_lock);
	if (!priv->active) {
		mtx_unlock(&priv->cmd_stat_lock);
		sx_xunlock(&priv->cmd_lock);
		return (-ENODEV);
	}
	idx = priv->cmd_ring.wp_idx;
	next_idx = (idx + 1) % priv->cmd_ring.nelem;
	if (next_idx == priv->cmd_ring.rp_idx) {
		mtx_unlock(&priv->cmd_stat_lock);
		sx_xunlock(&priv->cmd_lock);
		return (-ENOSPC);
	}
	cmd_dma = priv->cmd_ring.dma_base + idx * sizeof(*cre);
	reinit_completion(&priv->cmd_comp);
	priv->cmd_pending_dma = cmd_dma;
	priv->cmd_status = 0;
	priv->cmd_waiting = true;
	mtx_unlock(&priv->cmd_stat_lock);

	cre = &priv->cmd_ring.base[idx];
	cre->ptr = 0;
	cre->dword[0] = 0;
	cre->dword[1] = htole32((chid << 24) | (cmd_type << 16));

	priv->cmd_ring.wp_idx = next_idx;
	wp = (uint64_t)priv->cmd_ring.dma_base +
	    (uint64_t)next_idx * sizeof(*cre);
	dma_wmb();
	priv->cmd_ctxt->wp = htole64(wp);
	mhi_wake_get(priv);
	mhi_write_db(priv->mhi_ctrl, priv->cmd_ring.db_off, wp);
	mhi_wake_put(priv);

	timeout = msecs_to_jiffies(priv->mhi_ctrl->timeout_ms != 0 ?
	    priv->mhi_ctrl->timeout_ms : 5000);
	ret = wait_for_completion_timeout(&priv->cmd_comp, timeout);
	mtx_lock(&priv->cmd_stat_lock);
	priv->cmd_waiting = false;
	status = priv->cmd_status;
	mtx_unlock(&priv->cmd_stat_lock);
	sx_xunlock(&priv->cmd_lock);

	if (ret == 0) {
		printf("linuxkpi_mhi: cmd %u ch %u timed out\n",
		    cmd_type, chid);
		return (-ETIMEDOUT);
	}
	if (status != MHI_EV_CC_SUCCESS) {
		printf("linuxkpi_mhi: cmd %u ch %u failed cc=%u\n",
		    cmd_type, chid, status);
		return (-EIO);
	}
	return (0);
}

static void
mhi_bhie_vec_free(struct device *dev, struct lkpi_bhie_vec *vec)
{
	size_t i;

	if (vec->segs != NULL) {
		for (i = 0; i < vec->nsegs; i++) {
			if (vec->segs[i].vaddr != NULL)
				dma_free_coherent(dev, vec->segs[i].len,
				    vec->segs[i].vaddr, vec->segs[i].dma_addr);
		}
		free(vec->segs, M_LKPIMHI);
		vec->segs = NULL;
		vec->nsegs = 0;
	}
	if (vec->tbl != NULL) {
		dma_free_coherent(dev, vec->tbl_sz, vec->tbl, vec->tbl_dma);
		vec->tbl = NULL;
		vec->tbl_sz = 0;
	}
}

static int
mhi_bhie_vec_alloc(struct device *dev, size_t total_sz, size_t seg_len,
    struct lkpi_bhie_vec *vec)
{
	size_t chunk, i, nsegs, rem;

	if (total_sz == 0 || seg_len == 0)
		return (-EINVAL);
	nsegs = howmany(total_sz, seg_len);
	if (nsegs == 0 ||
	    nsegs > UINT32_MAX / sizeof(struct bhi_vec_entry))
		return (-EINVAL);

	vec->segs = mallocarray(nsegs, sizeof(*vec->segs), M_LKPIMHI,
	    M_WAITOK | M_ZERO);
	vec->nsegs = nsegs;
	vec->tbl_sz = sizeof(struct bhi_vec_entry) * nsegs;
	vec->tbl = dma_alloc_coherent(dev, vec->tbl_sz, &vec->tbl_dma,
	    GFP_KERNEL);
	if (vec->tbl == NULL) {
		mhi_bhie_vec_free(dev, vec);
		return (-ENOMEM);
	}

	for (i = 0, rem = total_sz; i < nsegs; i++) {
		chunk = min(rem, seg_len);
		vec->segs[i].vaddr = dma_alloc_coherent(dev, chunk,
		    &vec->segs[i].dma_addr, GFP_KERNEL);
		if (vec->segs[i].vaddr == NULL) {
			mhi_bhie_vec_free(dev, vec);
			return (-ENOMEM);
		}
		vec->segs[i].len = chunk;
		vec->tbl[i].dma_addr = htole64((uint64_t)vec->segs[i].dma_addr);
		vec->tbl[i].size = htole64(chunk);
		rem -= chunk;
	}
	return (0);
}

static void
mhi_free_boot_fw_dma(struct lkpi_mhi_priv *priv)
{
	struct device *dev;

	dev = priv->mhi_ctrl->cntrl_dev;
	mhi_bhie_vec_free(dev, &priv->fbc_img);
	if (priv->sbl_buf != NULL) {
		dma_free_coherent(dev, priv->sbl_sz, priv->sbl_buf,
		    priv->sbl_dma);
		priv->sbl_buf = NULL;
	}
}

static void
mhi_rddm_program(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;

	mhi_ctrl = priv->mhi_ctrl;
	if (priv->rddm_img.tbl == NULL || priv->bhie_off == 0)
		return;

	mhi_write_reg64(mhi_ctrl, priv->bhie_off + BHIE_RXVECADDR_LOW_OFFS,
	    (uint64_t)priv->rddm_img.tbl_dma);
	mhi_write_reg(mhi_ctrl, priv->bhie_off + BHIE_RXVECSIZE_OFFS,
	    (uint32_t)priv->rddm_img.tbl_sz);
	mhi_write_reg(mhi_ctrl, priv->bhie_off + BHIE_RXVECDB_OFFS, 1);
}

static int
mhi_bhi_poll_sbl(struct lkpi_mhi_priv *priv, uint32_t *statusp, uint32_t *eep)
{
	uint32_t ee, status, tx_status;

	status = mhi_read_reg(priv->mhi_ctrl, priv->bhi_off + BHI_STATUS);
	ee = mhi_get_ee(priv);
	*statusp = status;
	*eep = ee;
	tx_status = status >> BHI_STATUS_SHIFT;
	if (tx_status == BHI_STATUS_ERROR)
		return (-EIO);
	if (ee == MHI_EE_SBL || ee == MHI_EE_AMSS || ee == MHI_EE_WFW)
		return (1);
	return (0);
}

static int
mhi_bhi_download_sbl(struct lkpi_mhi_priv *priv, const uint8_t *fw_data,
    size_t fw_sz)
{
	struct mhi_controller *mhi_ctrl;
	uint64_t timeout_us;
	uint32_t ee, status, timeout_ms;
	size_t sbl_sz;
	int poll_rc, ret;

	mhi_ctrl = priv->mhi_ctrl;
	sbl_sz = mhi_ctrl->sbl_size != 0 ? mhi_ctrl->sbl_size : 512 * 1024;
	if (sbl_sz > fw_sz)
		sbl_sz = fw_sz;

	priv->sbl_buf = dma_alloc_coherent(mhi_ctrl->cntrl_dev, sbl_sz,
	    &priv->sbl_dma, GFP_KERNEL);
	if (priv->sbl_buf == NULL)
		return (-ENOMEM);
	priv->sbl_sz = sbl_sz;
	memcpy(priv->sbl_buf, fw_data, sbl_sz);

	if (bootverbose)
		printf("linuxkpi_mhi: BHI SBL dma=0x%jx sz=0x%zx fw_sz=0x%zx "
		    "magic=0x%08x mhictrl=0x%x mhistatus=0x%x mhiver=0x%x "
		    "chdb=0x%x erdb=0x%x\n",
		    (uintmax_t)priv->sbl_dma, sbl_sz, fw_sz,
		    fw_sz >= 4 ? le32dec(fw_data) : 0,
		    mhi_read_reg(mhi_ctrl, MHICTRL),
		    mhi_read_reg(mhi_ctrl, MHISTATUS),
		    mhi_read_reg(mhi_ctrl, MHIVER),
		    priv->chdb_off, priv->erdb_off);

	mhi_write_reg(mhi_ctrl, priv->bhi_off + BHI_STATUS, 0);
	mhi_write_reg(mhi_ctrl, priv->bhi_off + BHI_INTVEC, 0);
	mhi_write_reg64(mhi_ctrl, priv->bhi_off + BHI_IMGADDR_LOW,
	    (uint64_t)priv->sbl_dma);
	mhi_write_reg(mhi_ctrl, priv->bhi_off + BHI_IMGSIZE, (uint32_t)sbl_sz);
	mhi_write_reg(mhi_ctrl, priv->bhi_off + BHI_IMGTXDB, 1);

	status = 0;
	ee = MHI_EE_PBL;
	timeout_ms = mhi_ctrl->timeout_ms != 0 ? mhi_ctrl->timeout_ms : 20000;
	timeout_us = (uint64_t)timeout_ms * USEC_PER_MSEC;
	ret = read_poll_timeout(mhi_bhi_poll_sbl, poll_rc, poll_rc != 0,
	    10 * USEC_PER_MSEC, timeout_us, false, priv, &status, &ee);
	if (poll_rc < 0) {
		printf("linuxkpi_mhi: BHI SBL download error "
		    "status=0x%x err=0x%x dbg=0x%x/0x%x/0x%x\n",
		    status,
		    mhi_read_reg(mhi_ctrl, priv->bhi_off + BHI_ERRCODE),
		    mhi_read_reg(mhi_ctrl, priv->bhi_off + BHI_ERRDBG1),
		    mhi_read_reg(mhi_ctrl, priv->bhi_off + BHI_ERRDBG2),
		    mhi_read_reg(mhi_ctrl, priv->bhi_off + BHI_ERRDBG3));
		return (poll_rc);
	}
	if (ret != 0) {
		printf("linuxkpi_mhi: BHI SBL timeout (ee=%u status=0x%x)\n",
		    ee, status);
		return (ret);
	}
	if (bootverbose)
		printf("linuxkpi_mhi: BHI SBL done (ee=%u status=0x%x "
		    "mhictrl=0x%x mhistatus=0x%x)\n",
		    ee, status, mhi_read_reg(mhi_ctrl, MHICTRL),
		    mhi_read_reg(mhi_ctrl, MHISTATUS));
	return (0);
}

static int
mhi_bhie_poll_amss(struct lkpi_mhi_priv *priv, uint32_t *statusp, uint32_t *eep)
{
	uint32_t ee, status, tx_status;

	status = mhi_read_reg(priv->mhi_ctrl,
	    priv->bhie_off + BHIE_TXVECSTATUS_OFFS);
	ee = mhi_get_ee(priv);
	*statusp = status;
	*eep = ee;
	tx_status = (status >> BHIE_TXVECSTATUS_SHIFT) & BHIE_TXVECSTATUS_MASK;
	if (tx_status == BHIE_TXVECSTATUS_ERROR)
		return (-EIO);
	if (tx_status == BHIE_TXVECSTATUS_COMPLETE &&
	    (ee == MHI_EE_AMSS || ee == MHI_EE_WFW))
		return (1);
	return (0);
}

static int
mhi_bhie_download_amss(struct lkpi_mhi_priv *priv, const uint8_t *fw_data,
    size_t fw_sz)
{
	struct mhi_controller *mhi_ctrl;
	uint64_t timeout_us;
	size_t i, off, seg_len;
	uint32_t ee, status, timeout_ms;
	int poll_rc, ret;

	mhi_ctrl = priv->mhi_ctrl;
	seg_len = mhi_ctrl->seg_len != 0 ? mhi_ctrl->seg_len : 512 * 1024;
	ret = mhi_bhie_vec_alloc(mhi_ctrl->cntrl_dev, fw_sz, seg_len,
	    &priv->fbc_img);
	if (ret != 0)
		return (ret);

	for (i = 0, off = 0; i < priv->fbc_img.nsegs; i++) {
		memcpy(priv->fbc_img.segs[i].vaddr, fw_data + off,
		    priv->fbc_img.segs[i].len);
		off += priv->fbc_img.segs[i].len;
	}

	mhi_write_reg64(mhi_ctrl, priv->bhie_off + BHIE_TXVECADDR_LOW_OFFS,
	    (uint64_t)priv->fbc_img.tbl_dma);
	mhi_write_reg(mhi_ctrl, priv->bhie_off + BHIE_TXVECSIZE_OFFS,
	    (uint32_t)priv->fbc_img.tbl_sz);
	mhi_write_reg(mhi_ctrl, priv->bhie_off + BHIE_TXVECDB_OFFS, 1);

	if (bootverbose)
		printf("linuxkpi_mhi: BHIe start bhie_off=0x%x vec_dma=0x%jx "
		    "vec_sz=0x%zx nsegs=%zu\n",
		    priv->bhie_off, (uintmax_t)priv->fbc_img.tbl_dma,
		    priv->fbc_img.tbl_sz, priv->fbc_img.nsegs);

	status = 0;
	ee = MHI_EE_SBL;
	timeout_ms = mhi_ctrl->timeout_ms != 0 ? mhi_ctrl->timeout_ms : 20000;
	timeout_us = (uint64_t)timeout_ms * USEC_PER_MSEC;
	ret = read_poll_timeout(mhi_bhie_poll_amss, poll_rc, poll_rc != 0,
	    10 * USEC_PER_MSEC, timeout_us, false, priv, &status, &ee);
	if (poll_rc < 0) {
		printf("linuxkpi_mhi: BHIe download error status=0x%x\n",
		    status);
		return (poll_rc);
	}
	if (ret != 0) {
		printf("linuxkpi_mhi: BHIe timeout (ee=%u status=0x%x "
		    "mhistatus=0x%x)\n",
		    ee, status, mhi_read_reg(mhi_ctrl, MHISTATUS));
		return (ret);
	}
	if (bootverbose)
		printf("linuxkpi_mhi: BHIe done (ee=%u status=0x%x "
		    "mhistatus=0x%x)\n",
		    ee, status, mhi_read_reg(mhi_ctrl, MHISTATUS));
	return (0);
}

static bool
mhi_poll_ready(struct mhi_controller *mhi_ctrl, uint32_t *statusp)
{
	uint32_t ctrl, status;

	ctrl = mhi_read_reg(mhi_ctrl, MHICTRL);
	status = mhi_read_reg(mhi_ctrl, MHISTATUS);
	*statusp = status;
	return ((ctrl & MHICTRL_RESET_MASK) == 0 &&
	    (status & MHISTATUS_READY_MASK) != 0);
}

static void
mhi_reset_all_ctxts(struct lkpi_mhi_priv *priv)
{
	struct mhi_chan_ctxt *cctxt;
	struct mhi_event_ctxt *ectxt;
	struct lkpi_mhi_chan *ch;
	struct lkpi_mhi_er *er;
	int i;

	mtx_lock(&priv->cmd_stat_lock);
	priv->cmd_ring.rp_idx = 0;
	priv->cmd_ring.wp_idx = 0;
	priv->cmd_waiting = false;
	mtx_unlock(&priv->cmd_stat_lock);
	memset(priv->cmd_ctxt, 0, sizeof(*priv->cmd_ctxt));
	priv->cmd_ctxt->rbase = htole64((uint64_t)priv->cmd_ring.dma_base);
	priv->cmd_ctxt->rlen = htole64(priv->cmd_ring.len);
	priv->cmd_ctxt->rp = htole64((uint64_t)priv->cmd_ring.dma_base);
	priv->cmd_ctxt->wp = htole64((uint64_t)priv->cmd_ring.dma_base);

	memset(priv->chan_ctxt, 0, priv->chan_ctxt_sz);
	for (i = 0; i < priv->num_chans; i++) {
		ch = &priv->chans[i];
		mtx_lock(&ch->lock);
		ch->ring.rp_idx = 0;
		ch->ring.wp_idx = 0;
		ch->started = false;
		cctxt = &priv->chan_ctxt[ch->num];
		cctxt->chcfg = htole32(ch->chcfg);
		cctxt->chtype = htole32(ch->dir == DMA_TO_DEVICE ?
		    MHI_CH_TYPE_OUTBOUND : MHI_CH_TYPE_INBOUND);
		cctxt->erindex = htole32(ch->er_idx);
		cctxt->rbase = htole64((uint64_t)ch->ring.dma_base);
		cctxt->rlen = htole64(ch->ring.len);
		cctxt->rp = htole64((uint64_t)ch->ring.dma_base);
		cctxt->wp = htole64((uint64_t)ch->ring.dma_base);
		mtx_unlock(&ch->lock);
	}

	memset(priv->er_ctxt, 0, priv->er_ctxt_sz);
	for (i = 0; i < priv->num_ers; i++) {
		er = &priv->ers[i];
		ectxt = &priv->er_ctxt[i];
		ectxt->intmod = htole32(er->intmod);
		ectxt->ertype = htole32(MHI_ER_TYPE_VALID);
		ectxt->msivec = htole32((uint32_t)er->irq_idx);
		ectxt->rbase = htole64((uint64_t)er->ring.dma_base);
		ectxt->rlen = htole64(er->ring.len);
		ectxt->rp = htole64((uint64_t)er->ring.dma_base);
		ectxt->wp = htole64((uint64_t)er->ring.dma_base);
	}
}

static int
mhi_init_mmio(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	struct lkpi_mhi_er *er;
	uint64_t timeout_us, wp;
	uint32_t cfg_reg, status, timeout_ms;
	int i, ret;
	uint8_t num_hw_ers;
	bool ready;

	mhi_ctrl = priv->mhi_ctrl;
	status = 0;
	timeout_ms = mhi_ctrl->timeout_ms != 0 ? mhi_ctrl->timeout_ms : 20000;
	timeout_us = (uint64_t)timeout_ms * USEC_PER_MSEC;

	/* Wait for MHI RESET to clear and READY bit to be set */
	ret = read_poll_timeout(mhi_poll_ready, ready, ready,
	    10 * USEC_PER_MSEC, timeout_us, false, mhi_ctrl, &status);
	if (ret != 0) {
		printf("linuxkpi_mhi: timed out waiting for MHI READY "
		    "(mhistatus=0x%x)\n", status);
		return (ret);
	}

	/*
	 * Program MHICFG NER (bits 23:16) and NHWER (bits 31:24), preserving
	 * NCH/NHWCH.
	 */
	num_hw_ers = 0;
	for (i = 0; i < priv->num_ers; i++) {
		if (priv->ers[i].hw_ev)
			num_hw_ers++;
	}
	cfg_reg = mhi_read_reg(mhi_ctrl, MHICFG);
	cfg_reg &= ~0xffff0000u;
	cfg_reg |= ((uint32_t)num_hw_ers << 24) |
	    ((uint32_t)priv->num_ers << 16);
	mhi_write_reg(mhi_ctrl, MHICFG, cfg_reg);

	/* Program context base addresses and IOVA limits */
	mhi_write_reg64(mhi_ctrl, CCABAP_LOWER, (uint64_t)priv->chan_ctxt_dma);
	mhi_write_reg64(mhi_ctrl, ECABAP_LOWER, (uint64_t)priv->er_ctxt_dma);
	mhi_write_reg64(mhi_ctrl, CRCBAP_LOWER, (uint64_t)priv->cmd_ctxt_dma);
	mhi_write_reg64(mhi_ctrl, MHICTRLBASE_LOWER,
	    (uint64_t)mhi_ctrl->iova_start);
	mhi_write_reg64(mhi_ctrl, MHICTRLLIMIT_LOWER,
	    (uint64_t)mhi_ctrl->iova_stop);
	mhi_write_reg64(mhi_ctrl, MHIDATABASE_LOWER,
	    (uint64_t)mhi_ctrl->iova_start);
	mhi_write_reg64(mhi_ctrl, MHIDATALIMIT_LOWER,
	    (uint64_t)mhi_ctrl->iova_stop);

	/*
	 * Fully restore command, channel, and event contexts before entering
	 * M0, as hardware mutates context state fields during runtime.
	 */
	mhi_reset_all_ctxts(priv);

	/*
	 * Expose (nelem - 1) free event descriptors to the device on each
	 * event ring by setting ectxt->wp to slot (nelem - 1) while ectxt->rp
	 * starts at slot 0.
	 */
	for (i = 0; i < priv->num_ers; i++) {
		er = &priv->ers[i];
		er->ring.rp_idx = 0;
		er->ring.wp_idx = er->ring.nelem - 1;
		wp = (uint64_t)er->ring.dma_base +
		    (uint64_t)er->ring.wp_idx *
		    sizeof(struct mhi_ring_element);
		priv->er_ctxt[i].wp = htole64(wp);
		mhi_write_db(mhi_ctrl, er->ring.db_off, wp);
	}

	/* Transition device to M0 */
	mhi_set_state(mhi_ctrl, MHI_STATE_M0);
	ret = mhi_wait_state(priv, MHI_STATE_M0, timeout_ms);
	if (ret != 0) {
		printf("linuxkpi_mhi: timed out waiting for M0 "
		    "(mhistatus=0x%x)\n",
		    mhi_read_reg(mhi_ctrl, MHISTATUS));
		return (ret);
	}

	mtx_lock(&priv->wake_lock);
	priv->wake_cnt = 0;
	mhi_wake_set_db_locked(priv, true, true);
	mtx_unlock(&priv->wake_lock);
	return (0);
}

struct mhi_controller *
linuxkpi_mhi_alloc_controller(void)
{
	struct mhi_controller *mhi_ctrl;

	mhi_ctrl = malloc(sizeof(*mhi_ctrl), M_LKPIMHI, M_WAITOK | M_ZERO);
	return (mhi_ctrl);
}

void
linuxkpi_mhi_free_controller(struct mhi_controller *mhi_ctrl)
{
	if (mhi_ctrl == NULL)
		return;
	free(mhi_ctrl, M_LKPIMHI);
}

int
linuxkpi_mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg)
{
	struct lkpi_mhi_priv *priv;

	if (mhi_ctrl == NULL || cfg == NULL)
		return (-EINVAL);

#define	CHECK_FIELD(_f)						\
	if (!mhi_ctrl->_f)					\
		return (-ENXIO);
	CHECK_FIELD(cntrl_dev);
	CHECK_FIELD(regs);
	CHECK_FIELD(irq);
	CHECK_FIELD(reg_len);
	CHECK_FIELD(nr_irqs);
	CHECK_FIELD(runtime_get);
	CHECK_FIELD(runtime_put);
	CHECK_FIELD(status_cb);
	CHECK_FIELD(read_reg);
	CHECK_FIELD(write_reg);
#undef CHECK_FIELD
	if (mhi_ctrl->nr_irqs <= 0)
		return (-EINVAL);

	priv = malloc(sizeof(*priv), M_LKPIMHI, M_WAITOK | M_ZERO);
	priv->mhi_ctrl = mhi_ctrl;
	priv->cfg = cfg;
	priv->mhi_dev.mhi_cntrl = mhi_ctrl;
	sx_init(&priv->cmd_lock, "lkpimhi_cmd");
	mtx_init(&priv->cmd_stat_lock, "lkpimhi_cmdst", NULL, MTX_DEF);
	mtx_init(&priv->wake_lock, "lkpimhi_wake", NULL, MTX_DEF);
	init_completion(&priv->cmd_comp);
	INIT_WORK(&priv->bhi_work, mhi_bhi_work);

	priv->wq = alloc_ordered_workqueue("lkpi_mhi", 0);
	if (priv->wq == NULL) {
		mtx_destroy(&priv->wake_lock);
		mtx_destroy(&priv->cmd_stat_lock);
		sx_destroy(&priv->cmd_lock);
		free(priv, M_LKPIMHI);
		return (-ENOMEM);
	}

	mhi_ctrl->mhi_dev = &priv->mhi_dev;
	mhi_ctrl->lkpi_priv = priv;

	return (0);
}

void
linuxkpi_mhi_unregister_controller(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_mhi_priv *priv;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return;

	priv = mhi_ctrl->lkpi_priv;
	if (priv->powered_up || priv->active)
		linuxkpi_mhi_power_down(mhi_ctrl, false);
	if (priv->prepared)
		linuxkpi_mhi_unprepare_after_power_down(mhi_ctrl);
	if (priv->wq != NULL) {
		destroy_workqueue(priv->wq);
		priv->wq = NULL;
	}
	mtx_destroy(&priv->wake_lock);
	mtx_destroy(&priv->cmd_stat_lock);
	sx_destroy(&priv->cmd_lock);
	mhi_ctrl->lkpi_priv = NULL;
	mhi_ctrl->mhi_dev = NULL;
	free(priv, M_LKPIMHI);
}

static int
mhi_prepare_mmio_and_rddm(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	const struct mhi_controller_config *cfg;
	size_t max_ch_db, seg_len;

	mhi_ctrl = priv->mhi_ctrl;
	cfg = priv->cfg;

	priv->chdb_off = mhi_read_reg(mhi_ctrl, CHDBOFF);
	priv->erdb_off = mhi_read_reg(mhi_ctrl, ERDBOFF);
	priv->bhi_off = mhi_read_reg(mhi_ctrl, BHI_OFFSET);
	priv->bhie_off = mhi_read_reg(mhi_ctrl, BHIE_OFFSET);

	max_ch_db = max(cfg->max_channels, MHI_DEV_WAKE_DB + 1);
	if (!mhi_reg_range_valid(mhi_ctrl, priv->bhi_off, BHI_MMIO_LEN) ||
	    !mhi_reg_range_valid(mhi_ctrl, priv->chdb_off, max_ch_db * 8) ||
	    !mhi_reg_range_valid(mhi_ctrl, priv->erdb_off,
	    (size_t)cfg->num_events * 8)) {
		printf("linuxkpi_mhi: invalid MMIO offsets "
		    "(bhi=0x%x chdb=0x%x erdb=0x%x reg_len=0x%zx)\n",
		    priv->bhi_off, priv->chdb_off, priv->erdb_off,
		    mhi_ctrl->reg_len);
		return (-EIO);
	}

	if (priv->bhie_off != 0 &&
	    !mhi_reg_range_valid(mhi_ctrl, priv->bhie_off, BHIE_MMIO_LEN)) {
		if (mhi_ctrl->fbc_download) {
			printf("linuxkpi_mhi: invalid BHIe offset 0x%x "
			    "(reg_len=0x%zx)\n", priv->bhie_off,
			    mhi_ctrl->reg_len);
			return (-EIO);
		}
		priv->bhie_off = 0;
	} else if (priv->bhie_off == 0 && mhi_ctrl->fbc_download) {
		printf("linuxkpi_mhi: BHIe offset missing for fbc_download\n");
		return (-EIO);
	}

	/* Clear BHIe TX/RX vector registers (POR values are undefined) */
	if (priv->bhie_off != 0) {
		mhi_write_reg64(mhi_ctrl,
		    priv->bhie_off + BHIE_TXVECADDR_LOW_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_TXVECSIZE_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_TXVECDB_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_TXVECSTATUS_OFFS, 0);
		mhi_write_reg64(mhi_ctrl,
		    priv->bhie_off + BHIE_RXVECADDR_LOW_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_RXVECSIZE_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_RXVECDB_OFFS, 0);
		mhi_write_reg(mhi_ctrl,
		    priv->bhie_off + BHIE_RXVECSTATUS_OFFS, 0);
		/*
		 * Allocate and program the BHIe RX vector table for firmware
		 * crash dumps (RDDM).  Even though host-side coredump
		 * extraction (mhi_download_rddm_image) is not wired up yet,
		 * Qualcomm firmware requires a valid BHIE_RXVEC target table
		 * when rddm_size != 0 in order to transition cleanly into
		 * MHI_EE_RDDM upon a crash and notify the driver's recovery
		 * work via MHI_CB_EE_RDDM.
		 */
		if (mhi_ctrl->rddm_size != 0) {
			seg_len = mhi_ctrl->seg_len != 0 ?
			    mhi_ctrl->seg_len : 512 * 1024;
			(void)mhi_bhie_vec_alloc(mhi_ctrl->cntrl_dev,
			    mhi_ctrl->rddm_size, seg_len, &priv->rddm_img);
			mhi_rddm_program(priv);
		}
	}
	return (0);
}

static int
mhi_alloc_ctxts_and_cmd_ring(struct lkpi_mhi_priv *priv)
{
	const struct mhi_controller_config *cfg;
	struct device *dev;

	cfg = priv->cfg;
	dev = priv->mhi_ctrl->cntrl_dev;

	priv->chan_ctxt_sz =
	    (size_t)cfg->max_channels * sizeof(struct mhi_chan_ctxt);
	priv->chan_ctxt = dma_alloc_coherent(dev, priv->chan_ctxt_sz,
	    &priv->chan_ctxt_dma, GFP_KERNEL);
	if (priv->chan_ctxt == NULL)
		return (-ENOMEM);
	memset(priv->chan_ctxt, 0, priv->chan_ctxt_sz);

	priv->er_ctxt_sz =
	    (size_t)cfg->num_events * sizeof(struct mhi_event_ctxt);
	priv->er_ctxt = dma_alloc_coherent(dev, priv->er_ctxt_sz,
	    &priv->er_ctxt_dma, GFP_KERNEL);
	if (priv->er_ctxt == NULL)
		return (-ENOMEM);
	memset(priv->er_ctxt, 0, priv->er_ctxt_sz);

	priv->cmd_ctxt = dma_alloc_coherent(dev, sizeof(*priv->cmd_ctxt),
	    &priv->cmd_ctxt_dma, GFP_KERNEL);
	if (priv->cmd_ctxt == NULL)
		return (-ENOMEM);
	memset(priv->cmd_ctxt, 0, sizeof(*priv->cmd_ctxt));

	priv->cmd_ring.nelem = MHI_CMD_RING_ELEMS;
	priv->cmd_ring.len = priv->cmd_ring.nelem *
	    sizeof(struct mhi_ring_element);
	priv->cmd_ring.base = dma_alloc_coherent(dev, priv->cmd_ring.len,
	    &priv->cmd_ring.dma_base, GFP_KERNEL);
	if (priv->cmd_ring.base == NULL)
		return (-ENOMEM);
	memset(priv->cmd_ring.base, 0, priv->cmd_ring.len);
	priv->cmd_ring.rp_idx = 0;
	priv->cmd_ring.wp_idx = 0;
	priv->cmd_ring.db_off = CRDB_LOWER;
	return (0);
}

static int
mhi_alloc_event_rings(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	const struct mhi_controller_config *cfg;
	const struct mhi_event_config *ecfg;
	struct device *dev;
	struct lkpi_mhi_er *er;
	int i;

	mhi_ctrl = priv->mhi_ctrl;
	cfg = priv->cfg;
	dev = mhi_ctrl->cntrl_dev;

	priv->ers = mallocarray((size_t)cfg->num_events, sizeof(*priv->ers),
	    M_LKPIMHI, M_WAITOK | M_ZERO);
	priv->num_ers = 0;
	for (i = 0; i < cfg->num_events; i++) {
		ecfg = &cfg->event_cfg[i];
		er = &priv->ers[i];

		if (ecfg->num_elements < 2 || ecfg->num_elements > 65536 ||
		    ecfg->irq < 0 || ecfg->irq_moderation_ms < 0)
			return (-EINVAL);
		er->mhi_ctrl = mhi_ctrl;
		er->idx = i;
		er->irq_idx = ecfg->irq < mhi_ctrl->nr_irqs ? ecfg->irq : 0;
		er->intmod =
		    ((uint32_t)ecfg->irq_moderation_ms & 0xffffu) << 16;
		er->hw_ev = (ecfg->hardware_event != 0);
		INIT_WORK(&er->work, mhi_process_er_work);
		mtx_init(&er->lock, "lkpimhi_er", NULL, MTX_DEF);
		priv->num_ers++;

		er->ring.nelem = (uint32_t)ecfg->num_elements;
		er->ring.len = (size_t)er->ring.nelem *
		    sizeof(struct mhi_ring_element);
		er->ring.base = dma_alloc_coherent(dev, er->ring.len,
		    &er->ring.dma_base, GFP_KERNEL);
		if (er->ring.base == NULL)
			return (-ENOMEM);
		memset(er->ring.base, 0, er->ring.len);
		er->ring.db_off = priv->erdb_off + (uint32_t)i * 8;
	}
	return (0);
}

static int
mhi_alloc_chans(struct lkpi_mhi_priv *priv)
{
	const struct mhi_controller_config *cfg;
	const struct mhi_channel_config *ccfg;
	struct device *dev;
	struct lkpi_mhi_chan *ch;
	size_t buf_len;
	uint32_t j;
	int i;

	cfg = priv->cfg;
	dev = priv->mhi_ctrl->cntrl_dev;
	buf_len = cfg->buf_len != 0 ? (size_t)cfg->buf_len :
	    MHI_DEFAULT_BUF_LEN;
	if (cfg->num_channels > 0)
		priv->chans = mallocarray((size_t)cfg->num_channels,
		    sizeof(*priv->chans), M_LKPIMHI, M_WAITOK | M_ZERO);
	priv->num_chans = 0;
	for (i = 0; i < cfg->num_channels; i++) {
		ccfg = &cfg->ch_cfg[i];
		ch = &priv->chans[i];

		if (ccfg->num < 0 || ccfg->num >= cfg->max_channels ||
		    ccfg->event_ring < 0 ||
		    ccfg->event_ring >= cfg->num_events ||
		    ccfg->num_elements < 2 || ccfg->num_elements > 65536 ||
		    mhi_find_chan(priv, (uint32_t)ccfg->num) != NULL)
			return (-EINVAL);
		mtx_init(&ch->lock, "lkpimhi_ch", NULL, MTX_DEF);
		priv->num_chans++;
		ch->num = (uint32_t)ccfg->num;
		ch->er_idx = (uint32_t)ccfg->event_ring;
		ch->dir = ccfg->dir;
		ch->buf_len = buf_len;
		ch->chcfg = MHI_CH_STATE_ENABLED |
		    (((uint32_t)ccfg->doorbell & 0x3u) << 8) |
		    (((uint32_t)ccfg->pollcfg & 0x3fu) << 10);

		ch->ring.nelem = (uint32_t)ccfg->num_elements;
		ch->ring.len = (size_t)ch->ring.nelem *
		    sizeof(struct mhi_ring_element);
		ch->ring.base = dma_alloc_coherent(dev, ch->ring.len,
		    &ch->ring.dma_base, GFP_KERNEL);
		if (ch->ring.base == NULL)
			return (-ENOMEM);
		memset(ch->ring.base, 0, ch->ring.len);
		ch->ring.db_off = priv->chdb_off + ch->num * 8;

		ch->bufs = mallocarray(ch->ring.nelem, sizeof(*ch->bufs),
		    M_LKPIMHI, M_WAITOK | M_ZERO);
		for (j = 0; j < ch->ring.nelem; j++) {
			ch->bufs[j].vaddr = dma_alloc_coherent(dev, buf_len,
			    &ch->bufs[j].dma_addr, GFP_KERNEL);
			if (ch->bufs[j].vaddr == NULL)
				return (-ENOMEM);
			ch->bufs[j].len = buf_len;
		}

		if (ccfg->name != NULL && strcmp(ccfg->name, "IPCR") == 0) {
			if (ch->dir == DMA_TO_DEVICE)
				priv->ipcr_tx = ch;
			else
				priv->ipcr_rx = ch;
		}
	}
	return (0);
}

static int
mhi_request_irqs(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	unsigned long irq_flags;
	int i, irq_idx, prev, ret;

	mhi_ctrl = priv->mhi_ctrl;
	/*
	 * Request MHI IRQs (vector 0 = BHI, vector 1+ = ERs).  Always include
	 * IRQF_SHARED so 1-MSI fallback and shared ER vectors work even when
	 * the controller leaves irq_flags == 0.
	 */
	irq_flags = mhi_ctrl->irq_flags | IRQF_SHARED;
	ret = request_irq(mhi_ctrl->irq[0], mhi_bhi_irq_handler, irq_flags,
	    "mhi_bhi", priv);
	if (ret != 0) {
		printf("linuxkpi_mhi: failed to request BHI irq %d: %d\n",
		    mhi_ctrl->irq[0], ret);
		return (ret);
	}
	for (i = 0; i < priv->num_ers; i++) {
		irq_idx = priv->ers[i].irq_idx;
		ret = request_irq(mhi_ctrl->irq[irq_idx], mhi_er_irq_handler,
		    irq_flags, "mhi_er", &priv->ers[i]);
		if (ret != 0) {
			printf("linuxkpi_mhi: failed to request ER%d irq %d: "
			    "%d\n", i, mhi_ctrl->irq[irq_idx], ret);
			while (--i >= 0) {
				prev = priv->ers[i].irq_idx;
				free_irq(mhi_ctrl->irq[prev], &priv->ers[i]);
			}
			free_irq(mhi_ctrl->irq[0], priv);
			return (ret);
		}
	}
	priv->irqs_requested = true;
	return (0);
}

int
linuxkpi_mhi_prepare_for_power_up(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_mhi_priv *priv;
	const struct mhi_controller_config *cfg;
	int ret;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return (-EINVAL);
	priv = mhi_ctrl->lkpi_priv;
	if (priv->prepared)
		return (0);

	cfg = priv->cfg;
	if (cfg->max_channels <= 0 || cfg->max_channels > 256 ||
	    cfg->num_events <= 0 || cfg->num_events > UINT8_MAX ||
	    cfg->num_channels < 0 || cfg->num_channels > cfg->max_channels ||
	    cfg->buf_len < 0 || cfg->buf_len > UINT16_MAX ||
	    cfg->event_cfg == NULL ||
	    (cfg->num_channels > 0 && cfg->ch_cfg == NULL) ||
	    mhi_ctrl->reg_len < MHI_MMIO_MIN_LEN)
		return (-EINVAL);

	ret = mhi_prepare_mmio_and_rddm(priv);
	if (ret != 0)
		return (ret);
	ret = mhi_alloc_ctxts_and_cmd_ring(priv);
	if (ret != 0)
		goto fail;
	ret = mhi_alloc_event_rings(priv);
	if (ret != 0)
		goto fail;
	ret = mhi_alloc_chans(priv);
	if (ret != 0)
		goto fail;
	ret = mhi_request_irqs(priv);
	if (ret != 0)
		goto fail;

	priv->prepared = true;
	return (0);

fail:
	linuxkpi_mhi_unprepare_after_power_down(mhi_ctrl);
	return (ret);
}

static void
mhi_sync_irqs(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	int i;

	if (!priv->irqs_requested)
		return;
	mhi_ctrl = priv->mhi_ctrl;
	synchronize_irq(mhi_ctrl->irq[0]);
	for (i = 0; i < priv->num_ers; i++)
		synchronize_irq(mhi_ctrl->irq[priv->ers[i].irq_idx]);
}

static int
mhi_boot_firmware(struct lkpi_mhi_priv *priv, uint32_t ee)
{
	struct mhi_controller *mhi_ctrl;
	const struct firmware *fw;
	const uint8_t *fw_data;
	size_t fw_sz;
	int ret;

	mhi_ctrl = priv->mhi_ctrl;
	fw = NULL;
	if (mhi_ctrl->fw_data != NULL && mhi_ctrl->fw_sz > 0) {
		fw_data = mhi_ctrl->fw_data;
		fw_sz = mhi_ctrl->fw_sz;
	} else if (mhi_ctrl->fw_image != NULL) {
		ret = request_firmware(&fw, mhi_ctrl->fw_image,
		    mhi_ctrl->cntrl_dev);
		if (ret != 0) {
			printf("linuxkpi_mhi: request_firmware(%s) "
			    "failed: %d\n", mhi_ctrl->fw_image, ret);
			return (ret);
		}
		fw_data = fw->data;
		fw_sz = fw->size;
	} else {
		printf("linuxkpi_mhi: no firmware provided\n");
		return (-ENOENT);
	}
	if (fw_data == NULL || fw_sz == 0) {
		ret = -EINVAL;
		goto out;
	}

	if (ee == MHI_EE_PBL) {
		ret = mhi_bhi_download_sbl(priv, fw_data, fw_sz);
		if (ret != 0)
			goto out;
	}

	ret = mhi_init_mmio(priv);
	if (ret != 0)
		goto out;
	if (bootverbose)
		printf("linuxkpi_mhi: M0 reached (ee=%u mhistatus=0x%x)\n",
		    mhi_get_ee(priv), mhi_read_reg(mhi_ctrl, MHISTATUS));

	if (mhi_ctrl->fbc_download) {
		ret = mhi_bhie_download_amss(priv, fw_data, fw_sz);
		if (ret != 0)
			goto out;
		mtx_lock(&priv->wake_lock);
		mhi_wake_set_db_locked(priv, true, true);
		mtx_unlock(&priv->wake_lock);
	}
	if (bootverbose)
		printf("linuxkpi_mhi: Mission Mode reached (ee=%u "
		    "mhistatus=0x%x)\n", mhi_get_ee(priv),
		    mhi_read_reg(mhi_ctrl, MHISTATUS));
out:
	if (fw != NULL)
		release_firmware(fw);
	return (ret);
}

static int
mhi_start_ipcr_chans(struct lkpi_mhi_priv *priv)
{
	struct mhi_controller *mhi_ctrl;
	const struct lkpi_mhi_ipcr_ops *ops;
	uint32_t i;
	int ret;

	mhi_ctrl = priv->mhi_ctrl;
	/*
	 * Start IPCR channels and register the QRTR endpoint (ops->on_ready)
	 * before posting RX buffers so early firmware QRTR frames cannot
	 * arrive before the endpoint is registered.
	 */
	if (priv->ipcr_tx != NULL) {
		ret = mhi_send_cmd(priv, priv->ipcr_tx->num,
		    MHI_PKT_TYPE_START_CHAN_CMD);
		if (ret != 0)
			return (ret);
		mtx_lock(&priv->ipcr_tx->lock);
		priv->ipcr_tx->started = true;
		mtx_unlock(&priv->ipcr_tx->lock);
	}
	if (priv->ipcr_rx != NULL) {
		ret = mhi_send_cmd(priv, priv->ipcr_rx->num,
		    MHI_PKT_TYPE_START_CHAN_CMD);
		if (ret != 0)
			return (ret);
		mtx_lock(&priv->ipcr_rx->lock);
		priv->ipcr_rx->started = true;
		mtx_unlock(&priv->ipcr_rx->lock);
	}

	priv->powered_up = true;
	if (mhi_ctrl->status_cb != NULL)
		mhi_ctrl->status_cb(mhi_ctrl, MHI_CB_EE_MISSION_MODE);

	if (bootverbose)
		printf("linuxkpi_mhi: IPCR channels started, notifying QRTR\n");
	ops = smp_load_acquire(&lkpi_mhi_ipcr_ops);
	if (ops != NULL && ops->on_ready != NULL)
		ops->on_ready(mhi_ctrl);

	if (priv->ipcr_rx != NULL) {
		mtx_lock(&priv->ipcr_rx->lock);
		if (priv->ipcr_rx->started) {
			for (i = 0; i < priv->ipcr_rx->ring.nelem - 1; i++)
				mhi_queue_rx_buf(priv, priv->ipcr_rx);
		}
		mtx_unlock(&priv->ipcr_rx->lock);
	}
	return (0);
}

int
linuxkpi_mhi_sync_power_up(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_mhi_priv *priv;
	uint32_t ee;
	int i, ret;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return (-EINVAL);
	priv = mhi_ctrl->lkpi_priv;
	if (!priv->prepared)
		return (-EINVAL);
	if (priv->powered_up || priv->active)
		return (-EBUSY);

	mhi_free_boot_fw_dma(priv);
	mhi_rddm_program(priv);
	priv->last_ee = MHI_EE_PBL;
	priv->syserr_notified = false;
	priv->active = true;

	ee = mhi_get_ee(priv);
	if (bootverbose)
		printf("linuxkpi_mhi: power up start (ee=%u mhistatus=0x%x "
		    "bhi=0x%x bhie=0x%x)\n",
		    ee, mhi_read_reg(mhi_ctrl, MHISTATUS),
		    priv->bhi_off, priv->bhie_off);

	if (ee != MHI_EE_AMSS && ee != MHI_EE_WFW)
		ret = mhi_boot_firmware(priv, ee);
	else
		ret = mhi_init_mmio(priv);
	if (ret != 0)
		goto fail_active;

	priv->last_ee = mhi_get_ee(priv);
	ret = mhi_start_ipcr_chans(priv);
	if (ret != 0)
		goto fail_active;
	return (0);

fail_active:
	priv->active = false;
	mhi_sync_irqs(priv);
	if (priv->wq != NULL)
		flush_workqueue(priv->wq);
	for (i = 0; i < priv->num_chans; i++) {
		mtx_lock(&priv->chans[i].lock);
		priv->chans[i].started = false;
		mtx_unlock(&priv->chans[i].lock);
	}
	mhi_free_boot_fw_dma(priv);
	return (ret);
}

void
linuxkpi_mhi_power_down(struct mhi_controller *mhi_ctrl, bool graceful)
{
	struct lkpi_mhi_priv *priv;
	const struct lkpi_mhi_ipcr_ops *ops;
	int i;
	bool was_up;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return;
	priv = mhi_ctrl->lkpi_priv;

	if (!priv->powered_up && !priv->active)
		return;

	was_up = priv->powered_up;
	priv->active = false;
	priv->powered_up = false;
	for (i = 0; i < priv->num_chans; i++) {
		mtx_lock(&priv->chans[i].lock);
		priv->chans[i].started = false;
		mtx_unlock(&priv->chans[i].lock);
	}
	mtx_lock(&priv->cmd_stat_lock);
	if (priv->cmd_waiting) {
		priv->cmd_status = 0xff;
		priv->cmd_waiting = false;
		complete(&priv->cmd_comp);
	}
	mtx_unlock(&priv->cmd_stat_lock);
	mhi_sync_irqs(priv);
	if (priv->wq != NULL)
		flush_workqueue(priv->wq);

	ops = smp_load_acquire(&lkpi_mhi_ipcr_ops);
	if (was_up && ops != NULL && ops->on_down != NULL)
		ops->on_down(mhi_ctrl);
	mtx_lock(&priv->wake_lock);
	priv->wake_cnt = 0;
	if (graceful && was_up &&
	    mhi_read_reg(mhi_ctrl, MHISTATUS) != 0xffffffffu) {
		mhi_wake_set_db_locked(priv, false, true);
		mtx_unlock(&priv->wake_lock);
		mhi_write_reg(mhi_ctrl, MHICTRL, MHICTRL_RESET_MASK);
		msleep(10);
	} else {
		priv->wake_set = false;
		mtx_unlock(&priv->wake_lock);
	}
	mhi_free_boot_fw_dma(priv);
}

void
linuxkpi_mhi_unprepare_after_power_down(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_mhi_priv *priv;
	struct lkpi_mhi_chan *ch;
	struct device *dev;
	uint32_t j;
	int i, irq_idx;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return;
	priv = mhi_ctrl->lkpi_priv;
	dev = mhi_ctrl->cntrl_dev;

	if (priv->powered_up || priv->active)
		linuxkpi_mhi_power_down(mhi_ctrl, false);

	priv->prepared = false;

	if (priv->irqs_requested) {
		for (i = 0; i < priv->num_ers; i++) {
			irq_idx = priv->ers[i].irq_idx;
			free_irq(mhi_ctrl->irq[irq_idx], &priv->ers[i]);
		}
		free_irq(mhi_ctrl->irq[0], priv);
		priv->irqs_requested = false;
	}

	if (priv->wq != NULL)
		flush_workqueue(priv->wq);

	/*
	 * linuxkpi_mhi_power_down() wakes priv->cmd_comp without holding
	 * cmd_lock; cycle cmd_lock as a drain barrier so any woken
	 * mhi_send_cmd() caller has finished before we tear down cmd_ring
	 * (or unregister destroys cmd_lock / cmd_stat_lock).
	 */
	sx_xlock(&priv->cmd_lock);
	sx_xunlock(&priv->cmd_lock);

	mhi_free_boot_fw_dma(priv);
	mhi_bhie_vec_free(dev, &priv->rddm_img);

	if (priv->chans != NULL) {
		for (i = 0; i < priv->num_chans; i++) {
			ch = &priv->chans[i];
			if (ch->bufs != NULL) {
				for (j = 0; j < ch->ring.nelem; j++) {
					if (ch->bufs[j].vaddr != NULL)
						dma_free_coherent(dev,
						    ch->bufs[j].len,
						    ch->bufs[j].vaddr,
						    ch->bufs[j].dma_addr);
				}
				free(ch->bufs, M_LKPIMHI);
			}
			if (ch->ring.base != NULL)
				dma_free_coherent(dev, ch->ring.len,
				    ch->ring.base, ch->ring.dma_base);
			mtx_destroy(&ch->lock);
		}
		free(priv->chans, M_LKPIMHI);
		priv->chans = NULL;
		priv->num_chans = 0;
		priv->ipcr_tx = NULL;
		priv->ipcr_rx = NULL;
	}

	if (priv->ers != NULL) {
		for (i = 0; i < priv->num_ers; i++) {
			if (priv->ers[i].ring.base != NULL)
				dma_free_coherent(dev, priv->ers[i].ring.len,
				    priv->ers[i].ring.base,
				    priv->ers[i].ring.dma_base);
			mtx_destroy(&priv->ers[i].lock);
		}
		free(priv->ers, M_LKPIMHI);
		priv->ers = NULL;
		priv->num_ers = 0;
	}

	if (priv->cmd_ring.base != NULL) {
		dma_free_coherent(dev, priv->cmd_ring.len,
		    priv->cmd_ring.base, priv->cmd_ring.dma_base);
		priv->cmd_ring.base = NULL;
	}
	if (priv->cmd_ctxt != NULL) {
		dma_free_coherent(dev, sizeof(*priv->cmd_ctxt),
		    priv->cmd_ctxt, priv->cmd_ctxt_dma);
		priv->cmd_ctxt = NULL;
	}
	if (priv->er_ctxt != NULL) {
		dma_free_coherent(dev, priv->er_ctxt_sz,
		    priv->er_ctxt, priv->er_ctxt_dma);
		priv->er_ctxt = NULL;
	}
	if (priv->chan_ctxt != NULL) {
		dma_free_coherent(dev, priv->chan_ctxt_sz,
		    priv->chan_ctxt, priv->chan_ctxt_dma);
		priv->chan_ctxt = NULL;
	}
}

static int
mhi_poll_wake(struct lkpi_mhi_priv *priv)
{
	uint32_t state, status;

	if (!priv->active)
		return (-ENODEV);
	status = mhi_read_reg(priv->mhi_ctrl, MHISTATUS);
	if (status == 0xffffffffu)
		return (-ENODEV);
	state = (status & MHISTATUS_MHISTATE_MASK) >> MHISTATUS_MHISTATE_SHIFT;
	if (state == MHI_STATE_M0 || state == MHI_STATE_M1)
		return (1);
	return (0);
}

/*
 * Runtime PM and M3 suspend/resume hooks (used for PCIe BAR wakeup from M2
 * low-power state and WoWLAN suspend where MHI remains powered across sleep).
 */
int
linuxkpi_mhi_device_get_sync(struct mhi_device *mhi_dev)
{
	struct mhi_controller *mhi_ctrl;
	struct lkpi_mhi_priv *priv;
	int poll_rc, ret;

	if (mhi_dev == NULL || mhi_dev->mhi_cntrl == NULL)
		return (-ENODEV);
	mhi_ctrl = mhi_dev->mhi_cntrl;
	priv = mhi_ctrl->lkpi_priv;
	if (priv == NULL || !priv->powered_up || !priv->active)
		return (-ENODEV);

	/*
	 * Fast path: if wake is already asserted the device is kept in M0.
	 * Otherwise poll atomically (callers may hold driver spinlocks) with
	 * a bounded timeout and abort immediately if the PCIe link is lost.
	 */
	if (mhi_wake_get(priv))
		return (0);

	ret = read_poll_timeout_atomic(mhi_poll_wake, poll_rc, poll_rc != 0,
	    50, 50 * USEC_PER_MSEC, false, priv);
	if (poll_rc < 0) {
		mhi_wake_put(priv);
		return (poll_rc);
	}
	if (ret != 0) {
		mhi_wake_put(priv);
		return (ret);
	}
	return (0);
}

void
linuxkpi_mhi_device_put(struct mhi_device *mhi_dev)
{
	struct lkpi_mhi_priv *priv;

	if (mhi_dev == NULL || mhi_dev->mhi_cntrl == NULL)
		return;
	priv = mhi_dev->mhi_cntrl->lkpi_priv;
	if (priv == NULL)
		return;
	mhi_wake_put(priv);
}

int
linuxkpi_mhi_pm_suspend(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_mhi_priv *priv;
	uint32_t timeout_ms;
	int ret;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return (-EINVAL);
	priv = mhi_ctrl->lkpi_priv;
	if (!priv->powered_up || !priv->active)
		return (-EINVAL);

	mtx_lock(&priv->wake_lock);
	mhi_wake_set_db_locked(priv, true, true);
	mtx_unlock(&priv->wake_lock);

	mhi_set_state(mhi_ctrl, MHI_STATE_M3);
	timeout_ms = mhi_ctrl->timeout_ms != 0 ? mhi_ctrl->timeout_ms : 2000;
	ret = mhi_wait_state(priv, MHI_STATE_M3, timeout_ms);
	if (ret == 0) {
		mtx_lock(&priv->wake_lock);
		mhi_wake_set_db_locked(priv, false, true);
		mtx_unlock(&priv->wake_lock);
	}
	return (ret);
}

int
linuxkpi_mhi_pm_resume(struct mhi_controller *mhi_ctrl, bool force)
{
	struct lkpi_mhi_priv *priv;
	struct lkpi_mhi_chan *ch;
	uint64_t wp;
	uint32_t state, timeout_ms;
	int i, ret;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return (-EINVAL);
	priv = mhi_ctrl->lkpi_priv;
	if (!priv->powered_up || !priv->active)
		return (-EINVAL);

	if (mhi_read_reg(mhi_ctrl, MHISTATUS) == 0xffffffffu)
		return (-EIO);
	state = mhi_get_state(priv);
	if (!force && state != MHI_STATE_M3 && state != MHI_STATE_M0 &&
	    state != MHI_STATE_M1 && state != MHI_STATE_M2)
		return (-EINVAL);

	mtx_lock(&priv->wake_lock);
	mhi_wake_set_db_locked(priv, true, true);
	mtx_unlock(&priv->wake_lock);
	if (mhi_get_state(priv) != MHI_STATE_M0) {
		mhi_set_state(mhi_ctrl, MHI_STATE_M0);
		timeout_ms = mhi_ctrl->timeout_ms != 0 ?
		    mhi_ctrl->timeout_ms : 2000;
		ret = mhi_wait_state(priv, MHI_STATE_M0, timeout_ms);
		if (ret != 0)
			return (ret);
	}

	/*
	 * Re-ring doorbells for software event rings and started non-empty
	 * channels whose doorbell writes may have been lost while the device
	 * was in M3/D3, matching Linux's mhi_pm_m0_transition().
	 */
	for (i = 0; i < priv->num_ers; i++) {
		if (!priv->ers[i].hw_ev)
			mhi_ring_er_db(priv, &priv->ers[i]);
	}
	for (i = 0; i < priv->num_chans; i++) {
		ch = &priv->chans[i];
		mtx_lock(&ch->lock);
		if (ch->started && ch->ring.rp_idx != ch->ring.wp_idx) {
			wp = ch->ring.dma_base +
			    (uint64_t)ch->ring.wp_idx *
			    sizeof(struct mhi_ring_element);
			mhi_write_db(mhi_ctrl, ch->ring.db_off, wp);
		}
		mtx_unlock(&ch->lock);
	}
	return (0);
}

void
linuxkpi_mhi_ipcr_register(const struct lkpi_mhi_ipcr_ops *ops)
{
	smp_store_release(&lkpi_mhi_ipcr_ops, ops);
}

int
linuxkpi_mhi_ipcr_send(struct mhi_controller *mhi_ctrl, const void *data,
    size_t len)
{
	struct lkpi_mhi_priv *priv;
	struct lkpi_mhi_chan *ch;
	struct mhi_ring_element *tre;
	uint32_t idx, next_idx;
	uint64_t wp;

	if (mhi_ctrl == NULL || mhi_ctrl->lkpi_priv == NULL)
		return (-ENODEV);
	priv = mhi_ctrl->lkpi_priv;
	ch = priv->ipcr_tx;
	if (ch == NULL)
		return (-ENODEV);
	if (len == 0 || len > ch->buf_len)
		return (-EMSGSIZE);

	mtx_lock(&ch->lock);
	if (!ch->started) {
		mtx_unlock(&ch->lock);
		return (-ENODEV);
	}
	idx = ch->ring.wp_idx;
	next_idx = (idx + 1) % ch->ring.nelem;
	if (next_idx == ch->ring.rp_idx) {
		mtx_unlock(&ch->lock);
		return (-ENOSPC);
	}

	memcpy(ch->bufs[idx].vaddr, data, len);
	dma_wmb();

	tre = &ch->ring.base[idx];
	tre->ptr = htole64((uint64_t)ch->bufs[idx].dma_addr);
	tre->dword[0] = htole32((uint32_t)(len & 0xffffu));
	tre->dword[1] = htole32((MHI_PKT_TYPE_TRANSFER << 16) |
	    MHI_TRE_DATA_IEOT);

	ch->ring.wp_idx = next_idx;
	wp = (uint64_t)ch->ring.dma_base + (uint64_t)next_idx * sizeof(*tre);
	dma_wmb();
	priv->chan_ctxt[ch->num].wp = htole64(wp);
	mhi_wake_get(priv);
	mhi_write_db(mhi_ctrl, ch->ring.db_off, wp);
	mhi_wake_put(priv);
	mtx_unlock(&ch->lock);

	return (0);
}
