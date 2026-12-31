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

/* -------------------------------------------------------------------------- */
/* QMI TLV Encoder / Decoder                                                  */
/* -------------------------------------------------------------------------- */

static int qmi_encode_struct(const struct qmi_elem_info *, uint8_t *, size_t,
    size_t *, const void *, int);

static int
qmi_encode_value(const struct qmi_elem_info *ei, uint8_t *dst, size_t dst_cap,
    size_t *pos, const void *field_ptr, size_t count, int dec_level)
{
	size_t i, nbytes, slen;
	int ret;

	switch (ei->data_type) {
	case QMI_UNSIGNED_1_BYTE:
		if (count > dst_cap - *pos)
			return (-ENOSPC);
		memcpy(dst + *pos, field_ptr, count);
		*pos += count;
		break;

	case QMI_UNSIGNED_2_BYTE:
		KASSERT(__is_aligned(field_ptr, 2),
		    ("%s: src %p not aligned to 2", __func__, field_ptr));
		if (count > (dst_cap - *pos) / 2)
			return (-ENOSPC);
		for (i = 0; i < count; i++)
			le16enc(dst + *pos + i * 2,
			    ((const uint16_t *)field_ptr)[i]);
		*pos += count * 2;
		break;

	case QMI_UNSIGNED_4_BYTE:
	case QMI_SIGNED_4_BYTE_ENUM:
		KASSERT(__is_aligned(field_ptr, 4),
		    ("%s: src %p not aligned to 4", __func__, field_ptr));
		if (count > (dst_cap - *pos) / 4)
			return (-ENOSPC);
		for (i = 0; i < count; i++)
			le32enc(dst + *pos + i * 4,
			    ((const uint32_t *)field_ptr)[i]);
		*pos += count * 4;
		break;

	case QMI_UNSIGNED_8_BYTE:
		KASSERT(__is_aligned(field_ptr, 8),
		    ("%s: src %p not aligned to 8", __func__, field_ptr));
		if (count > (dst_cap - *pos) / 8)
			return (-ENOSPC);
		for (i = 0; i < count; i++)
			le64enc(dst + *pos + i * 8,
			    ((const uint64_t *)field_ptr)[i]);
		*pos += count * 8;
		break;

	case QMI_STRING:
		if (ei->elem_len == 0 || ei->array_type != NO_ARRAY)
			return (-EINVAL);
		slen = strnlen(field_ptr, ei->elem_len);
		if (slen >= ei->elem_len)
			return (-EINVAL);
		if (dec_level > 1) {
			if (ei->elem_len <= UINT8_MAX + 1) {
				if (1 > dst_cap - *pos)
					return (-ENOSPC);
				dst[(*pos)++] = (uint8_t)slen;
			} else {
				if (slen > UINT16_MAX)
					return (-EINVAL);
				if (2 > dst_cap - *pos)
					return (-ENOSPC);
				le16enc(dst + *pos, (uint16_t)slen);
				*pos += 2;
			}
		}
		if (slen > dst_cap - *pos)
			return (-ENOSPC);
		memcpy(dst + *pos, field_ptr, slen);
		*pos += slen;
		break;

	case QMI_STRUCT:
		if (ei->ei_array == NULL ||
		    (count > 0 && ei->elem_size == 0) ||
		    ckd_mul(&nbytes, count, ei->elem_size))
			return (-EINVAL);
		for (i = 0; i < count; i++) {
			ret = qmi_encode_struct(ei->ei_array, dst, dst_cap,
			    pos, (const uint8_t *)field_ptr +
			    i * ei->elem_size, dec_level + 1);
			if (ret != 0)
				return (ret);
		}
		break;

	default:
		return (-EINVAL);
	}

	return (0);
}

/*
 * Encode a C struct into QMI wire format according to its qmi_elem_info table.
 *
 * At dec_level == 1 (top-level message fields), each present field is wrapped
 * in a 3-byte TLV header ([uint8_t type][uint16_t len_le][value]), optional
 * presence is gated by a preceding QMI_OPT_FLAG byte, and top-level strings
 * derive their wire length directly from the enclosing TLV length.
 *
 * At dec_level > 1 (fields nested inside a QMI_STRUCT), fields are packed
 * sequentially without TLV headers, and nested QMI_STRING fields carry an
 * explicit 1-byte (elem_len <= UINT8_MAX + 1) or 2-byte length prefix.
 */
static int
qmi_encode_struct(const struct qmi_elem_info *ei_array, uint8_t *dst,
    size_t dst_cap, size_t *pos, const void *c_struct, int dec_level)
{
	const struct qmi_elem_info *ei;
	const uint8_t *base, *field_ptr;
	size_t tlv_hdr_pos, val_start;
	uint32_t count, data_len_sz, data_len_val;
	uint8_t valid;
	int ret;
	bool has_data_len;

	if (dec_level > 8)
		return (-EINVAL);

	base = c_struct;
	data_len_val = 0;
	data_len_sz = 0;
	has_data_len = false;

	for (ei = ei_array; ei != NULL && ei->data_type != QMI_EOTI; ei++) {
		if (ei->data_type == QMI_OPT_FLAG) {
			valid = *(const uint8_t *)(base + ei->offset);
			has_data_len = false;
			if (!valid) {
				/* Skip optional DATA_LEN (if any) and field */
				if ((ei + 1)->data_type == QMI_DATA_LEN)
					ei++;
				if ((ei + 1)->data_type != QMI_EOTI)
					ei++;
			}
			continue;
		}

		if (ei->data_type == QMI_DATA_LEN) {
			if (ei->elem_size != sizeof(uint8_t) &&
			    ei->elem_size != sizeof(uint16_t) &&
			    ei->elem_size != sizeof(uint32_t))
				return (-EINVAL);
			KASSERT(__is_aligned(base + ei->offset,
			    sizeof(uint32_t)),
			    ("%s: data_len %p not aligned to %zu", __func__,
			    base + ei->offset, sizeof(uint32_t)));
			has_data_len = true;
			data_len_sz = ei->elem_size;
			data_len_val =
			    *(const uint32_t *)(const void *)(base + ei->offset);
			continue;
		}

		tlv_hdr_pos = 0;
		field_ptr = base + ei->offset;
		if (dec_level == 1) {
			if (3 > dst_cap - *pos)
				return (-ENOSPC);
			tlv_hdr_pos = *pos;
			dst[*pos] = ei->tlv_type;
			*pos += 3;
		}
		val_start = *pos;

		if (ei->array_type == VAR_LEN_ARRAY) {
			count = has_data_len ? data_len_val : ei->elem_len;
			if (count > ei->elem_len)
				return (-EINVAL);
			if (has_data_len) {
				if (data_len_sz > dst_cap - *pos)
					return (-ENOSPC);
				switch (data_len_sz) {
				case 1:
					if (count > UINT8_MAX)
						return (-EINVAL);
					dst[*pos] = (uint8_t)count;
					break;
				case 2:
					if (count > UINT16_MAX)
						return (-EINVAL);
					le16enc(dst + *pos, (uint16_t)count);
					break;
				case 4:
					le32enc(dst + *pos, count);
					break;
				default:
					return (-EINVAL);
				}
				*pos += data_len_sz;
			}
		} else {
			count = ei->elem_len != 0 ? ei->elem_len : 1;
		}
		has_data_len = false;

		ret = qmi_encode_value(ei, dst, dst_cap, pos, field_ptr,
		    count, dec_level);
		if (ret != 0)
			return (ret);

		if (dec_level == 1) {
			if (*pos - val_start > UINT16_MAX)
				return (-EMSGSIZE);
			le16enc(dst + tlv_hdr_pos + 1,
			    (uint16_t)(*pos - val_start));
		}
	}
	return (0);
}

static const struct qmi_elem_info *
qmi_find_ei(const struct qmi_elem_info *ei_array, uint8_t tlv_type,
    const struct qmi_elem_info **opt_eip, const struct qmi_elem_info **len_eip)
{
	const struct qmi_elem_info *ei, *len_ei, *opt_ei;

	opt_ei = NULL;
	len_ei = NULL;
	*opt_eip = NULL;
	*len_eip = NULL;

	for (ei = ei_array; ei != NULL && ei->data_type != QMI_EOTI; ei++) {
		if (ei->data_type == QMI_OPT_FLAG) {
			opt_ei = ei;
			continue;
		}
		if (ei->data_type == QMI_DATA_LEN) {
			len_ei = ei;
			continue;
		}
		if (ei->tlv_type == tlv_type) {
			*opt_eip = opt_ei;
			*len_eip = len_ei;
			return (ei);
		}
		opt_ei = NULL;
		len_ei = NULL;
	}
	return (NULL);
}

static int
qmi_decode_value(const struct qmi_elem_info *ei,
    const struct qmi_elem_info *len_ei, const uint8_t *src, size_t src_len,
    size_t *pos, void *c_struct, int dec_level);

static int
qmi_decode_nested(const struct qmi_elem_info *ei_array, const uint8_t *src,
    size_t src_len, size_t *pos, void *c_struct, int dec_level)
{
	const struct qmi_elem_info *ei, *len_ei;
	int ret;

	len_ei = NULL;
	for (ei = ei_array; ei != NULL && ei->data_type != QMI_EOTI; ei++) {
		if (ei->data_type == QMI_OPT_FLAG)
			continue;
		if (ei->data_type == QMI_DATA_LEN) {
			len_ei = ei;
			continue;
		}
		ret = qmi_decode_value(ei, len_ei, src, src_len, pos, c_struct,
		    dec_level);
		len_ei = NULL;
		if (ret != 0)
			return (ret);
	}
	return (0);
}

static int
qmi_decode_value(const struct qmi_elem_info *ei,
    const struct qmi_elem_info *len_ei, const uint8_t *src, size_t src_len,
    size_t *pos, void *c_struct, int dec_level)
{
	uint8_t *base;
	void *dst;
	size_t count, i, len_sz, nbytes, slen;
	int ret;

	if (dec_level > 8)
		return (-EINVAL);

	base = c_struct;
	dst = base + ei->offset;

	if (ei->array_type == VAR_LEN_ARRAY) {
		if (len_ei != NULL) {
			len_sz = len_ei->elem_size;
			if (len_sz > src_len - *pos)
				return (-EINVAL);
			switch (len_sz) {
			case 1:
				count = src[*pos];
				break;
			case 2:
				count = le16dec(src + *pos);
				break;
			case 4:
				count = le32dec(src + *pos);
				break;
			default:
				return (-EINVAL);
			}
			if (count > ei->elem_len)
				return (-EINVAL);
			KASSERT(__is_aligned(base + len_ei->offset,
			    sizeof(uint32_t)),
			    ("%s: data_len %p not aligned to %zu", __func__,
			    base + len_ei->offset, sizeof(uint32_t)));
			*(uint32_t *)(void *)(base + len_ei->offset) = count;
			*pos += len_sz;
		} else {
			count = ei->elem_len;
		}
	} else {
		count = ei->elem_len != 0 ? ei->elem_len : 1;
	}

	switch (ei->data_type) {
	case QMI_UNSIGNED_1_BYTE:
		if (count > src_len - *pos)
			return (-EINVAL);
		memcpy(dst, src + *pos, count);
		*pos += count;
		break;

	case QMI_UNSIGNED_2_BYTE:
		KASSERT(__is_aligned(dst, 2),
		    ("%s: dst %p not aligned to 2", __func__, dst));
		if (count > (src_len - *pos) / 2)
			return (-EINVAL);
		for (i = 0; i < count; i++)
			((uint16_t *)dst)[i] = le16dec(src + *pos + i * 2);
		*pos += count * 2;
		break;

	case QMI_UNSIGNED_4_BYTE:
	case QMI_SIGNED_4_BYTE_ENUM:
		KASSERT(__is_aligned(dst, 4),
		    ("%s: dst %p not aligned to 4", __func__, dst));
		if (count > (src_len - *pos) / 4)
			return (-EINVAL);
		for (i = 0; i < count; i++)
			((uint32_t *)dst)[i] = le32dec(src + *pos + i * 4);
		*pos += count * 4;
		break;

	case QMI_UNSIGNED_8_BYTE:
		KASSERT(__is_aligned(dst, 8),
		    ("%s: dst %p not aligned to 8", __func__, dst));
		if (count > (src_len - *pos) / 8)
			return (-EINVAL);
		for (i = 0; i < count; i++)
			((uint64_t *)dst)[i] = le64dec(src + *pos + i * 8);
		*pos += count * 8;
		break;

	case QMI_STRING:
		if (ei->elem_len == 0 || ei->array_type != NO_ARRAY)
			return (-EINVAL);
		if (dec_level > 1) {
			if (ei->elem_len <= UINT8_MAX + 1) {
				if (1 > src_len - *pos)
					return (-EINVAL);
				slen = src[(*pos)++];
			} else {
				if (2 > src_len - *pos)
					return (-EINVAL);
				slen = le16dec(src + *pos);
				*pos += 2;
			}
		} else {
			slen = src_len - *pos;
		}
		if (slen > src_len - *pos || slen >= ei->elem_len)
			return (-EINVAL);
		memcpy(dst, src + *pos, slen);
		((char *)dst)[slen] = '\0';
		*pos += slen;
		break;

	case QMI_STRUCT:
		if (ei->ei_array == NULL ||
		    (count > 0 && ei->elem_size == 0) ||
		    ckd_mul(&nbytes, count, ei->elem_size))
			return (-EINVAL);
		for (i = 0; i < count; i++) {
			ret = qmi_decode_nested(ei->ei_array, src, src_len,
			    pos, base + ei->offset + i * ei->elem_size,
			    dec_level + 1);
			if (ret != 0)
				return (ret);
		}
		break;

	default:
		return (-EINVAL);
	}

	return (0);
}

#define	QMI_OPT_TLV_TYPE_START		0x10

static int
qmi_decode_message(const uint8_t *buf, size_t len,
    const struct qmi_elem_info *ei_array, void *c_struct)
{
	const struct qmi_elem_info *ei, *len_ei, *opt_ei;
	uint8_t *base;
	size_t off, sub_pos;
	uint32_t seen_mandatory;
	uint16_t tlv_len;
	uint8_t tlv_type;
	int ret;
	bool prev_opt;

	if (ei_array == NULL || c_struct == NULL)
		return (0);

	/*
	 * Clear top-level optional presence flags and variable-length counts
	 * first so callers reusing a destination struct across messages never
	 * observe stale flags from a prior decode.
	 */
	base = c_struct;
	for (ei = ei_array; ei->data_type != QMI_EOTI; ei++) {
		if (ei->data_type == QMI_OPT_FLAG) {
			base[ei->offset] = 0;
		} else if (ei->data_type == QMI_DATA_LEN) {
			KASSERT(__is_aligned(base + ei->offset,
			    sizeof(uint32_t)),
			    ("%s: data_len %p not aligned to %zu", __func__,
			    base + ei->offset, sizeof(uint32_t)));
			*(uint32_t *)(void *)(base + ei->offset) = 0;
		}
	}

	off = 0;
	seen_mandatory = 0;
	while (off < len) {
		if (len - off < 3)
			return (-EINVAL);
		tlv_type = buf[off];
		tlv_len = le16dec(buf + off + 1);
		off += 3;
		if (tlv_len > len - off)
			return (-EINVAL);

		ei = qmi_find_ei(ei_array, tlv_type, &opt_ei, &len_ei);
		if (ei == NULL) {
			if (tlv_type < QMI_OPT_TLV_TYPE_START)
				return (-EINVAL);
		} else {
			sub_pos = 0;
			ret = qmi_decode_value(ei, len_ei, buf + off, tlv_len,
			    &sub_pos, c_struct, 1);
			if (ret != 0)
				return (ret);
			if (opt_ei != NULL)
				base[opt_ei->offset] = 1;
			if (tlv_type < QMI_OPT_TLV_TYPE_START)
				seen_mandatory |= (1u << tlv_type);
		}
		off += tlv_len;
	}

	/* Verify that every mandatory top-level TLV was present. */
	prev_opt = false;
	for (ei = ei_array; ei->data_type != QMI_EOTI; ei++) {
		if (ei->data_type == QMI_OPT_FLAG) {
			prev_opt = true;
			continue;
		}
		if (ei->data_type == QMI_DATA_LEN)
			continue;
		if (!prev_opt && ei->tlv_type < QMI_OPT_TLV_TYPE_START &&
		    (seen_mandatory & (1u << ei->tlv_type)) == 0)
			return (-EPROTO);
		prev_opt = false;
	}

	return (0);
}

/* -------------------------------------------------------------------------- */
/* QMI Handle Worker & Public API                                             */
/* -------------------------------------------------------------------------- */

static void
qmi_handle_rx_pkt(struct lkpi_qmi_priv *priv, const struct sockaddr_qrtr *sq,
    const uint8_t *data, size_t len)
{
	struct sockaddr_qrtr sq_copy;
	const struct qmi_header *hdr;
	const struct qmi_msg_handler *h;
	struct qmi_txn *txn;
	void *decoded;
	uint16_t msg_id, msg_len, txn_id;
	int ret;

	if (len < sizeof(*hdr))
		return;

	hdr = (const struct qmi_header *)data;
	txn_id = le16toh(hdr->txn_id);
	msg_id = le16toh(hdr->msg_id);
	msg_len = le16toh(hdr->msg_len);
	if (msg_len > len - sizeof(*hdr))
		return;

	mtx_lock(&priv->lock);
	if (priv->connected &&
	    (sq->sq_node != priv->peer_node ||
	    sq->sq_port != priv->peer_port)) {
		mtx_unlock(&priv->lock);
		return;
	}

	if (hdr->type == QMI_RESPONSE) {
		list_for_each_entry(txn, &priv->txns, list) {
			if (txn->id == txn_id) {
				list_del_init(&txn->list);
				txn->result = qmi_decode_message(
				    data + sizeof(*hdr), msg_len, txn->ei,
				    txn->dest);
				complete(&txn->completion);
				break;
			}
		}
		mtx_unlock(&priv->lock);
		return;
	}
	mtx_unlock(&priv->lock);

	if (hdr->type != QMI_INDICATION || priv->handle->handler == NULL)
		return;

	for (h = priv->handle->handler; h->fn != NULL; h++) {
		if (h->type != QMI_INDICATION || h->msg_id != msg_id)
			continue;
		decoded = NULL;
		ret = 0;
		if (h->decoded_size > 0) {
			decoded = malloc(h->decoded_size, M_LKPIQMI,
			    M_WAITOK | M_ZERO);
			ret = qmi_decode_message(data + sizeof(*hdr), msg_len,
			    h->ei, decoded);
		}
		if (ret == 0) {
			sq_copy = *sq;
			h->fn(priv->handle, &sq_copy, NULL, decoded);
		} else {
			printf("linuxkpi_qmi: decode ind 0x%x failed: %d\n",
			    msg_id, ret);
		}
		free(decoded, M_LKPIQMI);
		break;
	}
}

static void
qmi_handle_work(struct work_struct *work)
{
	struct lkpi_qmi_priv *priv;
	struct lkpi_qmi_srv_event *ev;
	struct lkpi_qmi_rx_item *item;

	priv = container_of(work, struct lkpi_qmi_priv, work);

	for (;;) {
		mtx_lock(&priv->lock);
		ev = list_first_entry_or_null(&priv->srv_events,
		    struct lkpi_qmi_srv_event, list);
		if (ev != NULL)
			list_del(&ev->list);
		mtx_unlock(&priv->lock);
		if (ev == NULL)
			break;

		if (ev->added) {
			if (priv->handle->ops.new_server != NULL)
				priv->handle->ops.new_server(priv->handle,
				    &ev->svc);
		} else {
			if (priv->handle->ops.del_server != NULL)
				priv->handle->ops.del_server(priv->handle,
				    &ev->svc);
		}
		free(ev, M_LKPIQMI);
	}

	for (;;) {
		mtx_lock(&priv->lock);
		item = list_first_entry_or_null(&priv->rx_queue,
		    struct lkpi_qmi_rx_item, list);
		if (item != NULL)
			list_del(&item->list);
		mtx_unlock(&priv->lock);
		if (item == NULL)
			break;

		qmi_handle_rx_pkt(priv, &item->sq, item->data, item->len);
		free(item->data, M_LKPIQMI);
		free(item, M_LKPIQMI);
	}
}

int
linuxkpi_qmi_handle_init(struct qmi_handle *handle, size_t max_msg_len,
    const struct qmi_ops *ops, const struct qmi_msg_handler *handler)
{
	struct lkpi_qmi_priv *priv;
	uint32_t port;
	int ret;

	if (handle == NULL)
		return (-EINVAL);

	priv = malloc(sizeof(*priv), M_LKPIQMI, M_WAITOK | M_ZERO);
	priv->handle = handle;
	priv->max_msg_len = sizeof(struct qmi_header) +
	    (max_msg_len != 0 ? min_t(size_t, max_msg_len, UINT16_MAX) : 4096);
	priv->next_txn_id = 1;
	mtx_init(&priv->lock, "lkpiqmi_hdl", NULL, MTX_DEF);
	INIT_LIST_HEAD(&priv->lookups);
	INIT_LIST_HEAD(&priv->txns);
	INIT_LIST_HEAD(&priv->rx_queue);
	INIT_LIST_HEAD(&priv->srv_events);
	INIT_WORK(&priv->work, qmi_handle_work);

	handle->handler = handler;
	if (ops != NULL)
		handle->ops = *ops;
	else
		memset(&handle->ops, 0, sizeof(handle->ops));

	sx_xlock(&qrtr_lock);
	ret = qrtr_alloc_port_locked(&port);
	if (ret != 0) {
		sx_xunlock(&qrtr_lock);
		mtx_destroy(&priv->lock);
		free(priv, M_LKPIQMI);
		return (ret);
	}
	priv->local_port = port;
	handle->sock = (int)port;
	handle->lkpi_priv = priv;
	list_add_tail(&priv->list, &qrtr_handles);
	sx_xunlock(&qrtr_lock);

	return (0);
}

void
linuxkpi_qmi_handle_release(struct qmi_handle *handle)
{
	struct lkpi_qmi_priv *priv;
	struct lkpi_qmi_lookup *l, *ltmp;
	struct lkpi_qmi_rx_item *item, *itmp;
	struct lkpi_qmi_srv_event *ev, *etmp;

	if (handle == NULL || handle->lkpi_priv == NULL)
		return;
	priv = handle->lkpi_priv;

	sx_xlock(&qrtr_lock);
	list_del(&priv->list);
	qrtr_send_del_client_locked(priv->local_port);
	sx_xunlock(&qrtr_lock);

	mtx_lock(&priv->lock);
	priv->closing = true;
	qmi_fail_txns_locked(priv, -ESHUTDOWN);
	mtx_unlock(&priv->lock);

	cancel_work_sync(&priv->work);

	mtx_lock(&priv->lock);
	qmi_fail_txns_locked(priv, -ESHUTDOWN);
	while (priv->pending_txns > 0)
		msleep(&priv->pending_txns, &priv->lock, 0, "qmirls", 0);
	list_for_each_entry_safe(l, ltmp, &priv->lookups, list) {
		list_del(&l->list);
		free(l, M_LKPIQMI);
	}
	list_for_each_entry_safe(item, itmp, &priv->rx_queue, list) {
		list_del(&item->list);
		free(item->data, M_LKPIQMI);
		free(item, M_LKPIQMI);
	}
	list_for_each_entry_safe(ev, etmp, &priv->srv_events, list) {
		list_del(&ev->list);
		free(ev, M_LKPIQMI);
	}
	mtx_unlock(&priv->lock);

	mtx_destroy(&priv->lock);
	handle->lkpi_priv = NULL;
	handle->sock = 0;
	free(priv, M_LKPIQMI);
}

int
linuxkpi_qmi_add_lookup(struct qmi_handle *handle, uint32_t service,
    uint32_t version, uint32_t instance)
{
	struct lkpi_qmi_priv *priv;
	struct lkpi_qmi_lookup *l;
	struct lkpi_qrtr_server *srv;

	if (handle == NULL || handle->lkpi_priv == NULL)
		return (-EINVAL);
	priv = handle->lkpi_priv;

	l = malloc(sizeof(*l), M_LKPIQMI, M_WAITOK | M_ZERO);
	l->service = service;
	l->version = version;
	l->instance = instance;

	sx_xlock(&qrtr_lock);
	mtx_lock(&priv->lock);
	if (priv->closing) {
		mtx_unlock(&priv->lock);
		sx_xunlock(&qrtr_lock);
		free(l, M_LKPIQMI);
		return (-ESHUTDOWN);
	}
	list_add_tail(&l->list, &priv->lookups);
	mtx_unlock(&priv->lock);

	/* Notify immediately if matching server already registered */
	list_for_each_entry(srv, &qrtr_servers, list) {
		if (qrtr_lookup_matches(l, srv->service, srv->version,
		    srv->instance)) {
			qrtr_enqueue_srv_event_locked(priv, srv->service,
			    srv->version, srv->instance, srv->node, srv->port,
			    true);
		}
	}
	sx_xunlock(&qrtr_lock);
	return (0);
}

int
linuxkpi_qmi_txn_init(struct qmi_handle *handle, struct qmi_txn *txn,
    const struct qmi_elem_info *ei, void *c_struct)
{
	struct lkpi_qmi_priv *priv;
	struct qmi_txn *existing;
	uint32_t tries;
	uint16_t cand;
	bool busy;

	if (handle == NULL || handle->lkpi_priv == NULL || txn == NULL)
		return (-EINVAL);
	priv = handle->lkpi_priv;

	memset(txn, 0, sizeof(*txn));
	txn->ei = ei;
	txn->dest = c_struct;
	txn->result = -ETIMEDOUT;
	INIT_LIST_HEAD(&txn->list);
	init_completion(&txn->completion);

	mtx_lock(&priv->lock);
	if (priv->closing) {
		mtx_unlock(&priv->lock);
		return (-ESHUTDOWN);
	}
	cand = 0;
	for (tries = 0; tries < UINT16_MAX; tries++) {
		cand = priv->next_txn_id++;
		if (priv->next_txn_id == 0)
			priv->next_txn_id = 1;
		busy = false;
		list_for_each_entry(existing, &priv->txns, list) {
			if (existing->id == cand) {
				busy = true;
				break;
			}
		}
		if (!busy)
			break;
		cand = 0;
	}
	if (cand == 0) {
		mtx_unlock(&priv->lock);
		return (-ENOSPC);
	}
	txn->qmi = handle;
	txn->id = cand;
	priv->pending_txns++;
	list_add_tail(&txn->list, &priv->txns);
	mtx_unlock(&priv->lock);

	return (0);
}

static int
qmi_txn_finish(struct lkpi_qmi_priv *priv, struct qmi_txn *txn)
{
	int res;

	mtx_lock(&priv->lock);
	if (!list_empty(&txn->list))
		list_del_init(&txn->list);
	res = txn->result;
	if (txn->qmi != NULL) {
		txn->qmi = NULL;
		KASSERT(priv->pending_txns > 0, ("qmi pending_txns underflow"));
		priv->pending_txns--;
		if (priv->pending_txns == 0 && priv->closing)
			wakeup(&priv->pending_txns);
	}
	mtx_unlock(&priv->lock);
	return (res);
}

void
linuxkpi_qmi_txn_cancel(struct qmi_txn *txn)
{
	struct qmi_handle *handle;

	if (txn == NULL)
		return;
	handle = txn->qmi;
	if (handle == NULL || handle->lkpi_priv == NULL)
		return;
	(void)qmi_txn_finish(handle->lkpi_priv, txn);
}

int
linuxkpi_qmi_txn_wait(struct qmi_txn *txn, unsigned long timeout)
{
	struct qmi_handle *handle;
	struct lkpi_qmi_priv *priv;

	if (txn == NULL)
		return (-EINVAL);
	handle = txn->qmi;
	if (handle == NULL || handle->lkpi_priv == NULL)
		return (-EINVAL);
	priv = handle->lkpi_priv;

	(void)wait_for_completion_timeout(&txn->completion, timeout);
	return (qmi_txn_finish(priv, txn));
}

ssize_t
linuxkpi_qmi_send_request(struct qmi_handle *handle, struct sockaddr_qrtr *sq,
    struct qmi_txn *txn, int msg_id, size_t len,
    const struct qmi_elem_info *ei, const void *c_struct)
{
	struct lkpi_qmi_priv *priv;
	struct lkpi_qrtr_node *qnode;
	struct qrtr_hdr_v1 *qhdr;
	struct qmi_header *hdr;
	uint32_t dst_node, dst_port;
	size_t cap, msg_len, pos, qrtr_len;
	uint8_t *qrtr_buf;
	int ret;

	if (handle == NULL || handle->lkpi_priv == NULL || txn == NULL)
		return (-EINVAL);
	if (len > UINT16_MAX)
		return (-EMSGSIZE);
	priv = handle->lkpi_priv;

	mtx_lock(&priv->lock);
	if (priv->closing) {
		mtx_unlock(&priv->lock);
		return (-ESHUTDOWN);
	}
	if (sq != NULL) {
		dst_node = sq->sq_node;
		dst_port = sq->sq_port;
	} else if (priv->connected) {
		dst_node = priv->peer_node;
		dst_port = priv->peer_port;
	} else {
		mtx_unlock(&priv->lock);
		return (-ENOTCONN);
	}
	mtx_unlock(&priv->lock);

	cap = sizeof(*qhdr) + sizeof(*hdr) + len;
	qrtr_buf = malloc(roundup2(cap, 4), M_LKPIQMI, M_WAITOK | M_ZERO);
	pos = sizeof(*qhdr) + sizeof(*hdr);

	if (ei != NULL && c_struct != NULL) {
		ret = qmi_encode_struct(ei, qrtr_buf, cap, &pos, c_struct, 1);
		if (ret != 0) {
			printf("linuxkpi_qmi: encode req 0x%x failed: %d\n",
			    msg_id, ret);
			free(qrtr_buf, M_LKPIQMI);
			return (ret);
		}
	}
	msg_len = pos - sizeof(*qhdr) - sizeof(*hdr);

	hdr = (struct qmi_header *)(qrtr_buf + sizeof(*qhdr));
	hdr->type = QMI_REQUEST;
	hdr->txn_id = htole16(txn->id);
	hdr->msg_id = htole16((uint16_t)msg_id);
	hdr->msg_len = htole16((uint16_t)msg_len);

	qrtr_format_frame(qrtr_buf, QRTR_TYPE_DATA, QRTR_HOST_NODE,
	    priv->local_port, dst_node, dst_port, NULL,
	    sizeof(*hdr) + msg_len);
	qrtr_len = roundup2(pos, 4);

	sx_xlock(&qrtr_lock);
	qnode = qrtr_find_node_by_host_nid_locked(dst_node);
	if (qnode == NULL ||
	    qrtr_find_ep_by_mhi_locked(qnode->mhi_ctrl) == NULL) {
		sx_xunlock(&qrtr_lock);
		free(qrtr_buf, M_LKPIQMI);
		return (-ENODEV);
	}
	qhdr = (struct qrtr_hdr_v1 *)qrtr_buf;
	qhdr->dst_node_id = htole32(qnode->wire_nid);
	ret = linuxkpi_mhi_ipcr_send(qnode->mhi_ctrl, qrtr_buf, qrtr_len);
	sx_xunlock(&qrtr_lock);

	if (ret != 0)
		printf("linuxkpi_qmi: send req 0x%x (len=%zu) failed: %d\n",
		    msg_id, sizeof(*hdr) + msg_len, ret);
	free(qrtr_buf, M_LKPIQMI);
	return (ret);
}
