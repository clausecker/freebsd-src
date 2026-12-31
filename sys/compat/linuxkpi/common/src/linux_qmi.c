/*
 * This file is in the public domain.
 */

#include <sys/param.h>
#include <sys/ckdint.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/systm.h>

#include <linux/completion.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mhi.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/socket.h>
#include <linux/workqueue.h>

/*
 * In-kernel Qualcomm QRTR (AF_QIPCRTR) router and QMI TLV codec for LinuxKPI.
 *
 * Architecture:
 *   1. QRTR transport (top half of file): bridges QMI client handles to MHI
 *      IPCR channels (linux_mhi.c), tracking remote service announcements
 *      (NEW_SERVER / DEL_SERVER / BYE), local client ports, and per-controller
 *      (mhi_ctrl, wire_nid) <-> host_nid address translation.
 *   2. QMI codec & transaction engine (bottom half of file): table-driven
 *      qmi_elem_info TLV encoder/decoder and synchronous/asynchronous QMI
 *      request, response, and indication dispatch.
 *
 * Locking order:
 *   - qrtr_lock (sx) -> priv->lock (mtx)
 *   - qrtr_lock (sx) -> MHI ch->lock (mtx, via linuxkpi_mhi_ipcr_send)
 */

static MALLOC_DEFINE(M_LKPIQMI, "lkpiqmi", "LinuxKPI QRTR/QMI compat");

/* QRTR v1 wire protocol definitions */
#define	QRTR_PROTO_VER_1		1
#define	QRTR_HOST_NODE			1
#define	QRTR_NODE_BCAST			0xffffffffu
#define	QRTR_PORT_CTRL			0xfffffffeu
#define	QRTR_MIN_CLIENT_PORT		0x100u

#define	QRTR_TYPE_DATA			1
#define	QRTR_TYPE_HELLO			2
#define	QRTR_TYPE_BYE			3
#define	QRTR_TYPE_NEW_SERVER		4
#define	QRTR_TYPE_DEL_SERVER		5
#define	QRTR_TYPE_DEL_CLIENT		6
#define	QRTR_TYPE_RESUME_TX		7

struct qrtr_hdr_v1 {
	uint32_t	version;
	uint32_t	type;
	uint32_t	src_node_id;
	uint32_t	src_port_id;
	uint32_t	confirm_rx;
	uint32_t	size;
	uint32_t	dst_node_id;
	uint32_t	dst_port_id;
} __packed;
CTASSERT(sizeof(struct qrtr_hdr_v1) == 32);

struct qrtr_ctrl_pkt {
	uint32_t	cmd;
	union {
		struct {
			uint32_t	service;
			uint32_t	instance;
			uint32_t	node;
			uint32_t	port;
		} __packed server;
		struct {
			uint32_t	node;
			uint32_t	port;
		} __packed client;
	} __packed;
} __packed;
CTASSERT(sizeof(struct qrtr_ctrl_pkt) == 20);

/* QMI wire header */
struct qmi_header {
	uint8_t		type;
	uint16_t	txn_id;
	uint16_t	msg_id;
	uint16_t	msg_len;
} __packed;
CTASSERT(sizeof(struct qmi_header) == 7);

struct qmi_elem_info qmi_response_type_v01_ei[] = {
	{
		.data_type = QMI_UNSIGNED_2_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint16_t),
		.array_type = NO_ARRAY,
		.tlv_type = QMI_COMMON_TLV_TYPE,
		.offset = offsetof(struct qmi_response_type_v01, result),
	},
	{
		.data_type = QMI_UNSIGNED_2_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint16_t),
		.array_type = NO_ARRAY,
		.tlv_type = QMI_COMMON_TLV_TYPE,
		.offset = offsetof(struct qmi_response_type_v01, error),
	},
	{
		.data_type = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type = QMI_COMMON_TLV_TYPE,
	},
};

struct lkpi_qrtr_endpoint {
	struct list_head	list;
	struct mhi_controller	*mhi_ctrl;
	bool			hello_sent;
};

/*
 * Maps an MHI controller's on-wire QRTR node ID (wire_nid, e.g. node 7 on
 * WCN6855) to a unique host-visible sockaddr_qrtr node ID (host_nid).
 * On a single card host_nid == wire_nid; if a second card's firmware uses the
 * same hardcoded wire_nid, it receives a distinct host_nid while outbound
 * frames still carry wire_nid on that controller's MHI IPCR link.
 */
struct lkpi_qrtr_node {
	struct list_head	list;
	struct mhi_controller	*mhi_ctrl;
	uint32_t		wire_nid;
	uint32_t		host_nid;
};

struct lkpi_qrtr_server {
	struct list_head	list;
	struct mhi_controller	*mhi_ctrl;
	uint32_t		service;
	uint32_t		version;
	uint32_t		instance;
	uint32_t		node;
	uint32_t		port;
};

struct lkpi_qmi_lookup {
	struct list_head	list;
	uint32_t		service;
	uint32_t		version;
	uint32_t		instance;
};

struct lkpi_qmi_rx_item {
	struct list_head	list;
	struct sockaddr_qrtr	sq;
	uint8_t			*data;
	size_t			len;
};

struct lkpi_qmi_srv_event {
	struct list_head	list;
	struct qmi_service	svc;
	bool			added;
};

struct lkpi_qmi_priv {
	struct list_head	list;
	struct qmi_handle	*handle;
	uint32_t		local_port;
	uint32_t		peer_node;
	uint32_t		peer_port;
	uint32_t		pending_txns;
	bool			connected;
	bool			closing;
	size_t			max_msg_len;
	uint16_t		next_txn_id;

	struct mtx		lock;
	struct list_head	lookups;
	struct list_head	txns;
	struct list_head	rx_queue;
	struct list_head	srv_events;
	struct work_struct	work;
};

static struct sx qrtr_lock;
SX_SYSINIT(lkpi_qrtr_lock, &qrtr_lock, "lkpiqrtr");
