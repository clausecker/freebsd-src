/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2022-2023 Bjoern A. Zeeb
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

#ifndef	_LINUXKPI_LINUX_MHI_H
#define	_LINUXKPI_LINUX_MHI_H

#include <linux/types.h>

/* Modem Host Interface (MHI) */

enum mhi_db_brst_mode {
	MHI_DB_BRST_DISABLE	= 2,
	MHI_DB_BRST_ENABLE	= 3,
};

enum mhi_er_data_type {
	MHI_ER_DATA		= 0,
	MHI_ER_CTRL		= 1,
};

enum mhi_callback {
	MHI_CB_SYS_ERROR,
	MHI_CB_BW_REQ,
	MHI_CB_EE_MISSION_MODE,
	MHI_CB_EE_RDDM,
	MHI_CB_FATAL_ERROR,
	MHI_CB_IDLE,
	MHI_CB_LPM_ENTER,
	MHI_CB_LPM_EXIT,
	MHI_CB_PENDING_DATA,
};

struct mhi_channel_config {
	const char		*name;
	int	auto_queue, dir, doorbell, doorbell_mode_switch, ee_mask, event_ring, lpm_notify, num, num_elements, offload_channel, pollcfg;
};

struct mhi_event_config {
	int	client_managed, data_type, hardware_event, irq, irq_moderation_ms, mode, num_elements, offload_channel, priority;
};

struct mhi_controller;

struct mhi_device {
	struct mhi_controller	*mhi_cntrl;
};

struct mhi_controller_config {
	const struct mhi_channel_config	*ch_cfg;
	struct mhi_event_config		*event_cfg;

	int	buf_len, max_channels, num_channels, num_events, use_bounce_buf;

	uint32_t			timeout_ms;
};

struct mhi_controller {
	struct device			*cntrl_dev;
	struct mhi_device		*mhi_dev;
	void				*regs;
	int				*irq;
	const char			*fw_image;
	const u8			*fw_data;
	size_t				fw_sz;

	bool				fbc_download;
	size_t				rddm_size;
	size_t				sbl_size;
	size_t				seg_len;
	size_t				reg_len;
	int				nr_irqs;
	unsigned long			irq_flags;
	uint32_t			timeout_ms;

	dma_addr_t			iova_start;
	dma_addr_t			iova_stop;

	int				(*runtime_get)(struct mhi_controller *);
	void				(*runtime_put)(struct mhi_controller *);
	void				(*status_cb)(struct mhi_controller *, enum mhi_callback);
	int				(*read_reg)(struct mhi_controller *, void __iomem *, uint32_t *);
	void				(*write_reg)(struct mhi_controller *, void __iomem *, uint32_t);

	/* LinuxKPI internal state */
	void				*lkpi_priv;
};

/* -------------------------------------------------------------------------- */

struct mhi_controller *linuxkpi_mhi_alloc_controller(void);
void linuxkpi_mhi_free_controller(struct mhi_controller *);
int linuxkpi_mhi_register_controller(struct mhi_controller *,
    const struct mhi_controller_config *);
void linuxkpi_mhi_unregister_controller(struct mhi_controller *);
int linuxkpi_mhi_prepare_for_power_up(struct mhi_controller *);
int linuxkpi_mhi_sync_power_up(struct mhi_controller *);
void linuxkpi_mhi_power_down(struct mhi_controller *, bool);
void linuxkpi_mhi_unprepare_after_power_down(struct mhi_controller *);
int linuxkpi_mhi_device_get_sync(struct mhi_device *);
void linuxkpi_mhi_device_put(struct mhi_device *);
int linuxkpi_mhi_pm_suspend(struct mhi_controller *);
int linuxkpi_mhi_pm_resume(struct mhi_controller *, bool);

/* Internal QRTR-over-MHI transport hooks */
struct lkpi_mhi_ipcr_ops {
	void	(*on_ready)(struct mhi_controller *);
	void	(*on_down)(struct mhi_controller *);
	void	(*on_rx)(struct mhi_controller *, const void *, size_t);
};
int linuxkpi_mhi_ipcr_send(struct mhi_controller *, const void *, size_t);
void linuxkpi_mhi_ipcr_register(const struct lkpi_mhi_ipcr_ops *);

/* -------------------------------------------------------------------------- */

static inline struct mhi_controller *
mhi_alloc_controller(void)
{
	return (linuxkpi_mhi_alloc_controller());
}

static inline void
mhi_free_controller(struct mhi_controller *mhi_ctrl)
{

	linuxkpi_mhi_free_controller(mhi_ctrl);
}

static inline int
mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg)
{

	return (linuxkpi_mhi_register_controller(mhi_ctrl, cfg));
}

static inline void
mhi_unregister_controller(struct mhi_controller *mhi_ctrl)
{

	linuxkpi_mhi_unregister_controller(mhi_ctrl);
}

static inline int
mhi_device_get_sync(struct mhi_device *mhi_dev)
{
	return (linuxkpi_mhi_device_get_sync(mhi_dev));
}

static inline void
mhi_device_put(struct mhi_device *mhi_dev)
{
	linuxkpi_mhi_device_put(mhi_dev);
}

static inline int
mhi_prepare_for_power_up(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_prepare_for_power_up(mhi_ctrl));
}

static inline int
mhi_sync_power_up(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_sync_power_up(mhi_ctrl));
}

static inline int
mhi_async_power_up(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_sync_power_up(mhi_ctrl));
}

static inline void
mhi_power_down(struct mhi_controller *mhi_ctrl, bool graceful)
{
	linuxkpi_mhi_power_down(mhi_ctrl, graceful);
}

static inline void
mhi_power_down_keep_dev(struct mhi_controller *mhi_ctrl, bool graceful)
{
	linuxkpi_mhi_power_down(mhi_ctrl, graceful);
}

static inline void
mhi_unprepare_after_power_down(struct mhi_controller *mhi_ctrl)
{
	linuxkpi_mhi_unprepare_after_power_down(mhi_ctrl);
}

static inline int
mhi_download_rddm_image(struct mhi_controller *mhi_ctrl __unused,
    bool in_panic __unused)
{
	return (-EOPNOTSUPP);
}

static inline int
mhi_pm_suspend(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_pm_suspend(mhi_ctrl));
}

static inline int
mhi_pm_resume(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_pm_resume(mhi_ctrl, false));
}

static inline int
mhi_pm_resume_force(struct mhi_controller *mhi_ctrl)
{
	return (linuxkpi_mhi_pm_resume(mhi_ctrl, true));
}

static inline int
mhi_force_rddm_mode(struct mhi_controller *mhi_ctrl __unused)
{
	return (-EOPNOTSUPP);
}

#endif	/* _LINUXKPI_LINUX_MHI_H */
