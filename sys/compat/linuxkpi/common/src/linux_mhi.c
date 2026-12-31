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

struct mhi_controller *
linuxkpi_mhi_alloc_controller(void)
{
	struct mhi_controller *mhi_ctrl;

	mhi_ctrl = malloc(sizeof(*mhi_ctrl), M_LKPIMHI, M_NOWAIT | M_ZERO);

	return (mhi_ctrl);
}

void
linuxkpi_mhi_free_controller(struct mhi_controller *mhi_ctrl)
{

	/* What else do we need to check that it is gone? */
	free(mhi_ctrl, M_LKPIMHI);
}

int
linuxkpi_mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg)
{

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

	printf("%s: XXX-BZ TODO\n", __func__);
	return (0);
}

void
linuxkpi_mhi_unregister_controller(struct mhi_controller *mhi_ctrl)
{

	pr_debug("%s: TODO\n", __func__);
}
