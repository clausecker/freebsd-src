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
static struct workqueue_struct *qrtr_wq;
static LIST_HEAD(qrtr_endpoints);
static LIST_HEAD(qrtr_nodes);
static LIST_HEAD(qrtr_handles);
static LIST_HEAD(qrtr_servers);
static uint32_t qrtr_next_nid = 2;
static uint32_t qrtr_next_port = QRTR_MIN_CLIENT_PORT;

static struct lkpi_qrtr_endpoint *
qrtr_find_ep_by_mhi_locked(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_qrtr_endpoint *ep;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	list_for_each_entry(ep, &qrtr_endpoints, list) {
		if (ep->mhi_ctrl == mhi_ctrl)
			return (ep);
	}
	return (NULL);
}

static struct lkpi_qrtr_node *
qrtr_find_node_by_host_nid_locked(uint32_t host_nid)
{
	struct lkpi_qrtr_node *qnode;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	list_for_each_entry(qnode, &qrtr_nodes, list) {
		if (qnode->host_nid == host_nid)
			return (qnode);
	}
	return (NULL);
}

static struct lkpi_qrtr_node *
qrtr_find_node_by_wire_locked(struct mhi_controller *mhi_ctrl,
    uint32_t wire_nid)
{
	struct lkpi_qrtr_node *qnode;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	list_for_each_entry(qnode, &qrtr_nodes, list) {
		if (qnode->mhi_ctrl == mhi_ctrl && qnode->wire_nid == wire_nid)
			return (qnode);
	}
	return (NULL);
}

static bool
qrtr_host_nid_in_use_locked(uint32_t host_nid)
{
	if (host_nid == 0 || host_nid == QRTR_HOST_NODE ||
	    host_nid >= QRTR_PORT_CTRL)
		return (true);
	return (qrtr_find_node_by_host_nid_locked(host_nid) != NULL);
}

static int
qrtr_resolve_wire_node_locked(struct mhi_controller *mhi_ctrl,
    uint32_t wire_nid, uint32_t *host_nidp)
{
	struct lkpi_qrtr_node *qnode;
	uint32_t cand, next, tries;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	if (qrtr_find_ep_by_mhi_locked(mhi_ctrl) == NULL)
		return (-ENODEV);
	qnode = qrtr_find_node_by_wire_locked(mhi_ctrl, wire_nid);
	if (qnode != NULL) {
		*host_nidp = qnode->host_nid;
		return (0);
	}

	if (!qrtr_host_nid_in_use_locked(wire_nid)) {
		cand = wire_nid;
	} else {
		cand = 0;
		for (tries = 0; tries < 0x10000; tries++) {
			next = qrtr_next_nid++;
			if (qrtr_next_nid >= QRTR_PORT_CTRL)
				qrtr_next_nid = 2;
			if (!qrtr_host_nid_in_use_locked(next)) {
				cand = next;
				break;
			}
		}
		if (cand == 0)
			return (-ENOSPC);
	}

	qnode = malloc(sizeof(*qnode), M_LKPIQMI, M_WAITOK | M_ZERO);
	qnode->mhi_ctrl = mhi_ctrl;
	qnode->wire_nid = wire_nid;
	qnode->host_nid = cand;
	list_add_tail(&qnode->list, &qrtr_nodes);
	*host_nidp = cand;
	return (0);
}

static int
qrtr_alloc_port_locked(uint32_t *portp)
{
	struct lkpi_qmi_priv *priv;
	uint32_t cand, tries;
	bool in_use;

	/*
	 * Allocate a client port in [QRTR_MIN_CLIENT_PORT, INT_MAX) so
	 * (int)local_port also serves directly as handle->sock for
	 * kernel_connect().
	 */
	sx_assert(&qrtr_lock, SA_XLOCKED);
	for (tries = 0; tries < 0x10000; tries++) {
		cand = qrtr_next_port++;
		if (qrtr_next_port >= (uint32_t)INT_MAX)
			qrtr_next_port = QRTR_MIN_CLIENT_PORT;

		in_use = false;
		list_for_each_entry(priv, &qrtr_handles, list) {
			if (priv->local_port == cand) {
				in_use = true;
				break;
			}
		}
		if (!in_use) {
			*portp = cand;
			return (0);
		}
	}
	return (-ENOSPC);
}

static void
qrtr_format_frame(uint8_t *buf, uint32_t type, uint32_t src_node,
    uint32_t src_port, uint32_t dst_node, uint32_t dst_port,
    const void *payload, size_t payload_len)
{
	struct qrtr_hdr_v1 *hdr;

	hdr = (struct qrtr_hdr_v1 *)buf;
	hdr->version = htole32(QRTR_PROTO_VER_1);
	hdr->type = htole32(type);
	hdr->src_node_id = htole32(src_node);
	hdr->src_port_id = htole32(src_port);
	hdr->confirm_rx = 0;
	hdr->size = htole32((uint32_t)payload_len);
	hdr->dst_node_id = htole32(dst_node);
	hdr->dst_port_id = htole32(dst_port);

	if (payload != NULL && payload_len > 0)
		memcpy(buf + sizeof(*hdr), payload, payload_len);
}

#define	QRTR_CTRL_FRAME_LEN	\
	roundup2(sizeof(struct qrtr_hdr_v1) + sizeof(struct qrtr_ctrl_pkt), 4)

static int
qrtr_send_ctrl(struct mhi_controller *mhi_ctrl, uint32_t type,
    uint32_t src_node, uint32_t src_port, uint32_t dst_node, uint32_t dst_port,
    const struct qrtr_ctrl_pkt *pkt)
{
	uint8_t frame[QRTR_CTRL_FRAME_LEN];

	if (mhi_ctrl == NULL)
		return (-ENODEV);
	memset(frame, 0, sizeof(frame));
	qrtr_format_frame(frame, type, src_node, src_port, dst_node, dst_port,
	    pkt, sizeof(*pkt));
	return (linuxkpi_mhi_ipcr_send(mhi_ctrl, frame, sizeof(frame)));
}

static void
qrtr_send_hello(struct mhi_controller *mhi_ctrl)
{
	struct qrtr_ctrl_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = htole32(QRTR_TYPE_HELLO);
	(void)qrtr_send_ctrl(mhi_ctrl, QRTR_TYPE_HELLO, QRTR_HOST_NODE,
	    QRTR_PORT_CTRL, QRTR_NODE_BCAST, QRTR_PORT_CTRL, &pkt);
}

static void
qrtr_send_resume_tx(struct mhi_controller *mhi_ctrl, uint32_t local_node,
    uint32_t local_port, uint32_t remote_node)
{
	struct qrtr_ctrl_pkt pkt;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = htole32(QRTR_TYPE_RESUME_TX);
	pkt.client.node = htole32(local_node);
	pkt.client.port = htole32(local_port);
	(void)qrtr_send_ctrl(mhi_ctrl, QRTR_TYPE_RESUME_TX, local_node,
	    QRTR_PORT_CTRL, remote_node, QRTR_PORT_CTRL, &pkt);
}

static void
qrtr_send_del_client_locked(uint32_t local_port)
{
	struct lkpi_qrtr_endpoint *ep;
	struct qrtr_ctrl_pkt pkt;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = htole32(QRTR_TYPE_DEL_CLIENT);
	pkt.client.node = htole32(QRTR_HOST_NODE);
	pkt.client.port = htole32(local_port);
	list_for_each_entry(ep, &qrtr_endpoints, list) {
		(void)qrtr_send_ctrl(ep->mhi_ctrl, QRTR_TYPE_DEL_CLIENT,
		    QRTR_HOST_NODE, QRTR_PORT_CTRL, QRTR_NODE_BCAST,
		    QRTR_PORT_CTRL, &pkt);
	}
}

static void
qmi_fail_txns_locked(struct lkpi_qmi_priv *priv, int err)
{
	struct qmi_txn *txn, *tmp;

	mtx_assert(&priv->lock, MA_OWNED);
	list_for_each_entry_safe(txn, tmp, &priv->txns, list) {
		list_del_init(&txn->list);
		txn->result = err;
		complete(&txn->completion);
	}
}

static bool
qrtr_lookup_matches(const struct lkpi_qmi_lookup *l, uint32_t service,
    uint32_t version, uint32_t instance)
{
	uint32_t filter, srv_inst;

	if (l->service != service)
		return (false);
	filter = (l->version & 0xffu) | (l->instance << 8);
	srv_inst = (version & 0xffu) | (instance << 8);
	if (filter != 0 && filter != srv_inst)
		return (false);
	return (true);
}

static void
qrtr_enqueue_srv_event_locked(struct lkpi_qmi_priv *priv, uint32_t service,
    uint32_t version, uint32_t instance, uint32_t node, uint32_t port,
    bool added)
{
	struct lkpi_qmi_srv_event *ev;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	ev = malloc(sizeof(*ev), M_LKPIQMI, M_WAITOK | M_ZERO);
	ev->svc.service = service;
	ev->svc.version = version;
	ev->svc.instance = instance;
	ev->svc.node = node;
	ev->svc.port = port;
	ev->added = added;

	mtx_lock(&priv->lock);
	if (priv->closing) {
		mtx_unlock(&priv->lock);
		free(ev, M_LKPIQMI);
		return;
	}
	list_add_tail(&ev->list, &priv->srv_events);
	mtx_unlock(&priv->lock);
	if (qrtr_wq != NULL)
		queue_work(qrtr_wq, &priv->work);
}

static void
qrtr_notify_server_removed_locked(const struct lkpi_qrtr_server *srv)
{
	struct lkpi_qmi_rx_item *item, *itmp;
	struct lkpi_qmi_priv *priv;
	struct lkpi_qmi_lookup *l;
	bool notify;

	sx_assert(&qrtr_lock, SA_XLOCKED);
	list_for_each_entry(priv, &qrtr_handles, list) {
		notify = false;
		mtx_lock(&priv->lock);
		if (!priv->closing) {
			if (priv->connected &&
			    priv->peer_node == srv->node &&
			    priv->peer_port == srv->port) {
				qmi_fail_txns_locked(priv, -ENETRESET);
				list_for_each_entry_safe(item, itmp,
				    &priv->rx_queue, list) {
					if (item->sq.sq_node == srv->node &&
					    item->sq.sq_port == srv->port) {
						list_del(&item->list);
						free(item->data, M_LKPIQMI);
						free(item, M_LKPIQMI);
					}
				}
				priv->connected = false;
				notify = true;
			} else if (!priv->connected) {
				list_for_each_entry(l, &priv->lookups, list) {
					if (qrtr_lookup_matches(l,
					    srv->service, srv->version,
					    srv->instance)) {
						notify = true;
						break;
					}
				}
			}
		}
		mtx_unlock(&priv->lock);
		if (notify)
			qrtr_enqueue_srv_event_locked(priv, srv->service,
			    srv->version, srv->instance, srv->node, srv->port,
			    false);
	}
}

static void
qrtr_rx_hello(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_qrtr_endpoint *ep;
	bool send_reply;

	send_reply = false;
	sx_xlock(&qrtr_lock);
	ep = qrtr_find_ep_by_mhi_locked(mhi_ctrl);
	if (ep != NULL && !ep->hello_sent) {
		ep->hello_sent = true;
		send_reply = true;
	}
	sx_xunlock(&qrtr_lock);

	if (send_reply)
		qrtr_send_hello(mhi_ctrl);
}

static void
qrtr_rx_bye(struct mhi_controller *mhi_ctrl, uint32_t wire_src_node)
{
	struct lkpi_qrtr_node *qnode;
	struct lkpi_qrtr_server *srv, *tmp;
	uint32_t node;

	sx_xlock(&qrtr_lock);
	qnode = qrtr_find_node_by_wire_locked(mhi_ctrl, wire_src_node);
	if (qnode != NULL) {
		node = qnode->host_nid;
		list_for_each_entry_safe(srv, tmp, &qrtr_servers, list) {
			if (srv->mhi_ctrl == mhi_ctrl && srv->node == node) {
				list_del(&srv->list);
				qrtr_notify_server_removed_locked(srv);
				free(srv, M_LKPIQMI);
			}
		}
	}
	sx_xunlock(&qrtr_lock);
}

static void
qrtr_rx_new_server(struct mhi_controller *mhi_ctrl, const uint8_t *payload,
    uint32_t size)
{
	const struct qrtr_ctrl_pkt *pkt;
	struct lkpi_qrtr_server *existing, *srv;
	struct lkpi_qmi_priv *priv;
	struct lkpi_qmi_lookup *l;
	uint32_t inst_raw, instance, node, port, svc, version, wire_node;
	bool matched;

	if (size < sizeof(*pkt))
		return;
	pkt = (const struct qrtr_ctrl_pkt *)payload;
	svc = le32toh(pkt->server.service);
	inst_raw = le32toh(pkt->server.instance);
	version = inst_raw & 0xffu;
	instance = inst_raw >> 8;
	wire_node = le32toh(pkt->server.node);
	port = le32toh(pkt->server.port);

	sx_xlock(&qrtr_lock);
	if (qrtr_resolve_wire_node_locked(mhi_ctrl, wire_node, &node) != 0) {
		sx_xunlock(&qrtr_lock);
		return;
	}
	if (bootverbose)
		printf("linuxkpi_qrtr: NEW_SERVER svc=0x%x ver=%u inst=%u "
		    "node=%u (wire=%u) port=%u\n",
		    svc, version, instance, node, wire_node, port);
	list_for_each_entry(existing, &qrtr_servers, list) {
		if (existing->mhi_ctrl == mhi_ctrl &&
		    existing->service == svc &&
		    existing->version == version &&
		    existing->instance == instance &&
		    existing->node == node &&
		    existing->port == port) {
			sx_xunlock(&qrtr_lock);
			return;
		}
	}

	srv = malloc(sizeof(*srv), M_LKPIQMI, M_WAITOK | M_ZERO);
	srv->mhi_ctrl = mhi_ctrl;
	srv->service = svc;
	srv->version = version;
	srv->instance = instance;
	srv->node = node;
	srv->port = port;
	list_add_tail(&srv->list, &qrtr_servers);

	list_for_each_entry(priv, &qrtr_handles, list) {
		matched = false;
		mtx_lock(&priv->lock);
		if (!priv->closing && !priv->connected) {
			list_for_each_entry(l, &priv->lookups, list) {
				if (qrtr_lookup_matches(l, svc, version,
				    instance)) {
					matched = true;
					break;
				}
			}
		}
		mtx_unlock(&priv->lock);
		if (matched)
			qrtr_enqueue_srv_event_locked(priv, svc, version,
			    instance, node, port, true);
	}
	sx_xunlock(&qrtr_lock);
}

static void
qrtr_rx_del_server(struct mhi_controller *mhi_ctrl, const uint8_t *payload,
    uint32_t size)
{
	const struct qrtr_ctrl_pkt *pkt;
	struct lkpi_qrtr_node *qnode;
	struct lkpi_qrtr_server *srv, *tmp;
	uint32_t inst_raw, instance, node, port, svc, version, wire_node;

	if (size < sizeof(*pkt))
		return;
	pkt = (const struct qrtr_ctrl_pkt *)payload;
	svc = le32toh(pkt->server.service);
	inst_raw = le32toh(pkt->server.instance);
	version = inst_raw & 0xffu;
	instance = inst_raw >> 8;
	wire_node = le32toh(pkt->server.node);
	port = le32toh(pkt->server.port);

	sx_xlock(&qrtr_lock);
	qnode = qrtr_find_node_by_wire_locked(mhi_ctrl, wire_node);
	if (qnode != NULL) {
		node = qnode->host_nid;
		list_for_each_entry_safe(srv, tmp, &qrtr_servers, list) {
			if (srv->mhi_ctrl == mhi_ctrl && srv->node == node &&
			    srv->port == port && srv->service == svc &&
			    srv->version == version &&
			    srv->instance == instance) {
				list_del(&srv->list);
				qrtr_notify_server_removed_locked(srv);
				free(srv, M_LKPIQMI);
			}
		}
	}
	sx_xunlock(&qrtr_lock);
}

static void
qrtr_rx_data(struct mhi_controller *mhi_ctrl, const uint8_t *payload,
    uint32_t size, uint32_t wire_src_node, uint32_t src_port,
    uint32_t dst_port, uint32_t confirm_rx)
{
	struct lkpi_qmi_rx_item *item;
	struct lkpi_qmi_priv *priv;
	uint32_t src_host_nid;

	if (confirm_rx != 0)
		qrtr_send_resume_tx(mhi_ctrl, QRTR_HOST_NODE, dst_port,
		    wire_src_node);
	if (size < sizeof(struct qmi_header))
		return;

	sx_xlock(&qrtr_lock);
	if (qrtr_resolve_wire_node_locked(mhi_ctrl, wire_src_node,
	    &src_host_nid) != 0) {
		sx_xunlock(&qrtr_lock);
		return;
	}
	list_for_each_entry(priv, &qrtr_handles, list) {
		if (priv->local_port != dst_port)
			continue;
		if (size <= priv->max_msg_len) {
			item = malloc(sizeof(*item), M_LKPIQMI,
			    M_WAITOK | M_ZERO);
			item->data = malloc(size, M_LKPIQMI, M_WAITOK);
			memcpy(item->data, payload, size);
			item->len = size;
			item->sq.sq_family = AF_QIPCRTR;
			item->sq.sq_node = src_host_nid;
			item->sq.sq_port = src_port;

			mtx_lock(&priv->lock);
			if (priv->closing) {
				mtx_unlock(&priv->lock);
				free(item->data, M_LKPIQMI);
				free(item, M_LKPIQMI);
			} else {
				list_add_tail(&item->list, &priv->rx_queue);
				mtx_unlock(&priv->lock);
				if (qrtr_wq != NULL)
					queue_work(qrtr_wq, &priv->work);
			}
		}
		break;
	}
	sx_xunlock(&qrtr_lock);
}

static void
qrtr_mhi_rx_cb(struct mhi_controller *mhi_ctrl, const void *data, size_t len)
{
	const struct qrtr_hdr_v1 *hdr;
	const uint8_t *payload;
	struct lkpi_qrtr_endpoint *ep;
	uint32_t confirm_rx, dst_port, size, src_port, type, ver;
	uint32_t wire_src_node;

	if (len < sizeof(*hdr))
		return;

	hdr = data;
	ver = le32toh(hdr->version);
	type = le32toh(hdr->type);
	wire_src_node = le32toh(hdr->src_node_id);
	src_port = le32toh(hdr->src_port_id);
	confirm_rx = le32toh(hdr->confirm_rx);
	size = le32toh(hdr->size);
	dst_port = le32toh(hdr->dst_port_id);

	if (ver != QRTR_PROTO_VER_1 || size > len - sizeof(*hdr))
		return;
	payload = (const uint8_t *)data + sizeof(*hdr);

	sx_xlock(&qrtr_lock);
	ep = qrtr_find_ep_by_mhi_locked(mhi_ctrl);
	sx_xunlock(&qrtr_lock);
	if (ep == NULL)
		return;

	switch (type) {
	case QRTR_TYPE_HELLO:
		qrtr_rx_hello(mhi_ctrl);
		break;
	case QRTR_TYPE_BYE:
		qrtr_rx_bye(mhi_ctrl, wire_src_node);
		break;
	case QRTR_TYPE_NEW_SERVER:
		qrtr_rx_new_server(mhi_ctrl, payload, size);
		break;
	case QRTR_TYPE_DEL_SERVER:
		qrtr_rx_del_server(mhi_ctrl, payload, size);
		break;
	case QRTR_TYPE_DATA:
		qrtr_rx_data(mhi_ctrl, payload, size, wire_src_node, src_port,
		    dst_port, confirm_rx);
		break;
	default:
		break;
	}
}

static void
qrtr_mhi_on_ready(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_qrtr_endpoint *ep;
	bool send_hello;

	send_hello = false;
	sx_xlock(&qrtr_lock);
	ep = qrtr_find_ep_by_mhi_locked(mhi_ctrl);
	if (ep == NULL) {
		ep = malloc(sizeof(*ep), M_LKPIQMI, M_WAITOK | M_ZERO);
		ep->mhi_ctrl = mhi_ctrl;
		ep->hello_sent = true;
		list_add_tail(&ep->list, &qrtr_endpoints);
		send_hello = true;
	} else if (!ep->hello_sent) {
		ep->hello_sent = true;
		send_hello = true;
	}
	sx_xunlock(&qrtr_lock);

	if (send_hello)
		qrtr_send_hello(mhi_ctrl);
}

static void
qrtr_mhi_on_down(struct mhi_controller *mhi_ctrl)
{
	struct lkpi_qrtr_endpoint *ep;
	struct lkpi_qrtr_node *qnode, *qtmp;
	struct lkpi_qrtr_server *srv, *tmp;

	sx_xlock(&qrtr_lock);
	ep = qrtr_find_ep_by_mhi_locked(mhi_ctrl);
	if (ep != NULL) {
		list_del(&ep->list);
		free(ep, M_LKPIQMI);
	}
	list_for_each_entry_safe(qnode, qtmp, &qrtr_nodes, list) {
		if (qnode->mhi_ctrl == mhi_ctrl) {
			list_del(&qnode->list);
			free(qnode, M_LKPIQMI);
		}
	}
	list_for_each_entry_safe(srv, tmp, &qrtr_servers, list) {
		if (srv->mhi_ctrl == mhi_ctrl) {
			list_del(&srv->list);
			qrtr_notify_server_removed_locked(srv);
			free(srv, M_LKPIQMI);
		}
	}
	sx_xunlock(&qrtr_lock);
}

static const struct lkpi_mhi_ipcr_ops lkpi_qrtr_ipcr_ops = {
	.on_ready	= qrtr_mhi_on_ready,
	.on_down	= qrtr_mhi_on_down,
	.on_rx		= qrtr_mhi_rx_cb,
};

static int
linuxkpi_qrtr_connect(int sd, const void *sa, size_t salen, int flags __unused)
{
	const struct sockaddr_qrtr *sq;
	struct lkpi_qmi_priv *priv;

	if (sd <= 0)
		return (-EBADF);
	sq = sa;
	if (sq == NULL || salen < sizeof(*sq) ||
	    sq->sq_family != AF_QIPCRTR)
		return (-EINVAL);

	sx_xlock(&qrtr_lock);
	list_for_each_entry(priv, &qrtr_handles, list) {
		if ((int)priv->local_port == sd) {
			mtx_lock(&priv->lock);
			priv->peer_node = sq->sq_node;
			priv->peer_port = sq->sq_port;
			priv->connected = true;
			mtx_unlock(&priv->lock);
			sx_xunlock(&qrtr_lock);
			return (0);
		}
	}
	sx_xunlock(&qrtr_lock);
	return (-EBADF);
}

static void
lkpi_qrtr_sysinit(void *arg __unused)
{
	qrtr_wq = alloc_ordered_workqueue("lkpi_qrtr", 0);
	linuxkpi_mhi_ipcr_register(&lkpi_qrtr_ipcr_ops);
	linuxkpi_register_kernel_connect(linuxkpi_qrtr_connect);
}

static void
lkpi_qrtr_sysuninit(void *arg __unused)
{
	struct lkpi_qrtr_endpoint *ep, *etmp;
	struct lkpi_qrtr_node *qnode, *qtmp;
	struct lkpi_qrtr_server *srv, *stmp;

	linuxkpi_register_kernel_connect(NULL);
	linuxkpi_mhi_ipcr_register(NULL);
	if (qrtr_wq != NULL) {
		destroy_workqueue(qrtr_wq);
		qrtr_wq = NULL;
	}
	sx_xlock(&qrtr_lock);
	list_for_each_entry_safe(srv, stmp, &qrtr_servers, list) {
		list_del(&srv->list);
		free(srv, M_LKPIQMI);
	}
	list_for_each_entry_safe(qnode, qtmp, &qrtr_nodes, list) {
		list_del(&qnode->list);
		free(qnode, M_LKPIQMI);
	}
	list_for_each_entry_safe(ep, etmp, &qrtr_endpoints, list) {
		list_del(&ep->list);
		free(ep, M_LKPIQMI);
	}
	sx_xunlock(&qrtr_lock);
}

SYSINIT(lkpi_qrtr_init, SI_SUB_DRIVERS, SI_ORDER_FIRST,
    lkpi_qrtr_sysinit, NULL);
SYSUNINIT(lkpi_qrtr_uninit, SI_SUB_DRIVERS, SI_ORDER_FIRST,
    lkpi_qrtr_sysuninit, NULL);

