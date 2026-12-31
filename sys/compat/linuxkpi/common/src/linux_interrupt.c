/*-
 * Copyright (c) 2010 Isilon Systems, Inc.
 * Copyright (c) 2010 iX Systems, Inc.
 * Copyright (c) 2010 Panasas, Inc.
 * Copyright (c) 2013-2015 Mellanox Technologies, Ltd.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/pci.h>

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/interrupt.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/taskqueue.h>

struct lkpi_irq_res {
	struct list_head	links;
	struct list_head	handlers;
	struct device		*dev;
	struct resource		*res;
	void			*tag;
	struct mtx		lock;
	struct task		resend_task;
	uint64_t		pass_gen;
	int			rid;
	u_int			refcnt;
	uint32_t		disable_depth;
	uint32_t		sync_waiters;
	bool			shared;
	bool			setting_up;
	bool			pending;
	bool			running;
	bool			intx_masked;
};

struct irq_ent {
	struct list_head	links;
	struct list_head	res_links;
	struct device		*dev;
	struct lkpi_irq_res	*ires;
	void			*arg;
	irqreturn_t		(*handler)(int, void *);
	irqreturn_t		(*thread_handler)(int, void *);
	uint64_t		pass_gen;
	unsigned int		irq;
	bool			running;
	bool			tearing_down;
};

struct lkpi_irq_aff {
	struct list_head	links;
	struct device		*dev;
	int			rid;
	cpumask_t		mask;
};

static struct mtx lkpi_irq_list_lock;
MTX_SYSINIT(lkpi_irq_list_lock, &lkpi_irq_list_lock, "lkpi_irq_list", MTX_DEF);
static LIST_HEAD(lkpi_irq_res_list);
static LIST_HEAD(lkpi_irq_aff_list);
static struct taskqueue *lkpi_irq_tq;

static void
lkpi_irq_tq_init(void *arg __unused)
{
	lkpi_irq_tq = taskqueue_create("lkpi_irq", M_WAITOK,
	    taskqueue_thread_enqueue, &lkpi_irq_tq);
	(void)taskqueue_start_threads(&lkpi_irq_tq, 1, PI_NET, "lkpi_irq");
}
SYSINIT(lkpi_irq_tq_init, SI_SUB_TASKQ, SI_ORDER_THIRD,
    lkpi_irq_tq_init, NULL);

static void
lkpi_irq_tq_uninit(void *arg __unused)
{
	if (lkpi_irq_tq != NULL) {
		taskqueue_free(lkpi_irq_tq);
		lkpi_irq_tq = NULL;
	}
}
SYSUNINIT(lkpi_irq_tq_uninit, SI_SUB_TASKQ, SI_ORDER_THIRD,
    lkpi_irq_tq_uninit, NULL);

static inline int
lkpi_irq_rid(struct device *dev, unsigned int irq)
{
	/* check for MSI- or MSIX- interrupt */
	if (irq >= dev->irq_start && irq < dev->irq_end)
		return (irq - dev->irq_start + 1);
	else
		return (0);
}

static struct lkpi_irq_res *
lkpi_irq_res_find_locked(struct device *dev, int rid)
{
	struct lkpi_irq_res *ires;

	mtx_assert(&lkpi_irq_list_lock, MA_OWNED);
	list_for_each_entry(ires, &lkpi_irq_res_list, links) {
		if (ires->dev == dev && ires->rid == rid && !ires->setting_up)
			return (ires);
	}
	return (NULL);
}

static struct lkpi_irq_aff *
lkpi_irq_aff_find_locked(struct device *dev, int rid)
{
	struct lkpi_irq_aff *aff;

	mtx_assert(&lkpi_irq_list_lock, MA_OWNED);
	list_for_each_entry(aff, &lkpi_irq_aff_list, links) {
		if (aff->dev == dev && aff->rid == rid)
			return (aff);
	}
	return (NULL);
}

static void
lkpi_devm_irq_aff_release(struct device *dev __unused, void *p)
{
	struct lkpi_irq_aff *aff;

	if (p == NULL)
		return;
	aff = p;
	mtx_lock(&lkpi_irq_list_lock);
	if (!list_empty(&aff->links))
		list_del_init(&aff->links);
	mtx_unlock(&lkpi_irq_list_lock);
}

static inline struct irq_ent *
lkpi_irq_ent_locked(struct device *dev, unsigned int irq, void *arg)
{
	struct irq_ent *irqe, *fallback;

	mtx_assert(&lkpi_irq_list_lock, MA_OWNED);
	fallback = NULL;
	list_for_each_entry(irqe, &dev->irqents, links) {
		if (irqe->irq != irq)
			continue;
		if (irqe->arg == arg)
			return (irqe);
		if (fallback == NULL)
			fallback = irqe;
	}

	return (arg == NULL ? fallback : NULL);
}

static irqreturn_t
lkpi_irq_default_primary_handler(int irq __unused, void *arg __unused)
{
	return (IRQ_WAKE_THREAD);
}

static void
lkpi_ires_intx_mask_locked(struct lkpi_irq_res *ires)
{
	uint16_t cmd;

	mtx_assert(&ires->lock, MA_OWNED);
	if (ires->rid != 0)
		return;
	cmd = pci_read_config(ires->dev->bsddev, PCIR_COMMAND, 2);
	if ((cmd & PCIM_CMD_INTxDIS) == 0) {
		pci_write_config(ires->dev->bsddev, PCIR_COMMAND,
		    cmd | PCIM_CMD_INTxDIS, 2);
		cmd = pci_read_config(ires->dev->bsddev, PCIR_COMMAND, 2);
	}
	if ((cmd & PCIM_CMD_INTxDIS) != 0)
		ires->intx_masked = true;
}

static bool
lkpi_ires_intx_unmask_locked(struct lkpi_irq_res *ires)
{
	uint16_t cmd;

	mtx_assert(&ires->lock, MA_OWNED);
	if (!ires->intx_masked)
		return (false);
	cmd = pci_read_config(ires->dev->bsddev, PCIR_COMMAND, 2);
	pci_write_config(ires->dev->bsddev, PCIR_COMMAND,
	    cmd & ~PCIM_CMD_INTxDIS, 2);
	ires->intx_masked = false;
	return (true);
}

static bool
lkpi_ires_enable_locked(struct lkpi_irq_res *ires)
{
	mtx_assert(&ires->lock, MA_OWNED);
	if (ires->disable_depth == 0)
		return (false);
	ires->disable_depth--;
	if (ires->disable_depth > 0)
		return (false);
	if (lkpi_ires_intx_unmask_locked(ires)) {
		ires->pending = false;
		return (false);
	}
	return (ires->pending && !ires->running && lkpi_irq_tq != NULL);
}

/*
 * Dispatch all Linux IRQ handlers (and optional threaded handlers) attached
 * to an IRQ resource in a single pass, matching Linux's
 * __handle_irq_event_percpu().
 *
 * disable_irq_nosync() may be called from inside an ithread (e.g. NAPI /
 * tasklet scheduling), where calling bus_teardown_intr() would self-deadlock
 * on iev_rmh and drop edge-triggered MSIs.  Instead, we use lazy software
 * disabling: if disable_irq_nosync() is called during a pass, remaining
 * sibling handlers on a shared vector still run in the current pass, and
 * subsequent interrupts while ires->disable_depth > 0 latch
 * ires->pending = true until enable_irq() schedules ires->resend_task on
 * lkpi_irq_tq.  For level-triggered legacy INTx (rid == 0), set
 * PCIM_CMD_INTxDIS in the PCI command register to prevent an interrupt storm
 * until enable_irq() clears it.
 */
static void
lkpi_ires_dispatch(struct lkpi_irq_res *ires, bool is_resend)
{
	struct irq_ent *found, *irqe;
	uint64_t pass;

	mtx_lock(&ires->lock);
	if (is_resend && !ires->pending) {
		mtx_unlock(&ires->lock);
		return;
	}
	if (ires->disable_depth > 0) {
		if (ires->rid == 0)
			lkpi_ires_intx_mask_locked(ires);
		if (!ires->intx_masked)
			ires->pending = true;
		mtx_unlock(&ires->lock);
		return;
	}
	if (ires->running) {
		ires->pending = true;
		mtx_unlock(&ires->lock);
		return;
	}
	ires->running = true;

	for (;;) {
		ires->pending = false;
		pass = ++ires->pass_gen;
		for (;;) {
			found = NULL;
			list_for_each_entry(irqe, &ires->handlers, res_links) {
				if (!irqe->tearing_down &&
				    irqe->pass_gen < pass) {
					found = irqe;
					break;
				}
			}
			if (found == NULL)
				break;
			found->pass_gen = pass;
			found->running = true;
			mtx_unlock(&ires->lock);

			if (found->handler(found->irq, found->arg) ==
			    IRQ_WAKE_THREAD && found->thread_handler != NULL) {
				THREAD_SLEEPING_OK();
				found->thread_handler(found->irq, found->arg);
				THREAD_NO_SLEEPING();
			}

			mtx_lock(&ires->lock);
			found->running = false;
			if (found->tearing_down)
				wakeup(found);
		}

		if (!ires->pending || ires->disable_depth > 0) {
			if (ires->disable_depth > 0 && ires->pending &&
			    ires->rid == 0) {
				lkpi_ires_intx_mask_locked(ires);
				if (ires->intx_masked)
					ires->pending = false;
			}
			ires->running = false;
			wakeup(ires);
			mtx_unlock(&ires->lock);
			return;
		}
	}
}

static void
lkpi_ires_intr(void *arg)
{
	struct lkpi_irq_res *ires;
	bool enqueue;

	ires = arg;
	if (linux_set_current_flags(curthread, M_NOWAIT) == 0) {
		lkpi_ires_dispatch(ires, false);
		return;
	}
	enqueue = false;
	mtx_lock(&ires->lock);
	ires->pending = true;
	if (ires->disable_depth == 0 && !ires->running && lkpi_irq_tq != NULL)
		enqueue = true;
	mtx_unlock(&ires->lock);
	if (enqueue)
		taskqueue_enqueue(lkpi_irq_tq, &ires->resend_task);
}

static void
lkpi_irq_resend_cb(void *context, int pending __unused)
{
	linux_set_current(curthread);
	THREAD_NO_SLEEPING();
	lkpi_ires_dispatch(context, true);
	THREAD_SLEEPING_OK();
}

static struct lkpi_irq_res *
lkpi_irq_res_acquire(struct device *dev, int rid, unsigned int irq,
    unsigned long flags, struct irq_ent *irqe, int *errp)
{
	cpumask_t aff_mask;
	struct lkpi_irq_aff *aff;
	struct lkpi_irq_res *found, *ires, *new_ires;
	struct resource *res;
	unsigned int resflags;
	int error;
	bool enqueue, have_aff, shared;

	shared = (flags & IRQF_SHARED) != 0;
	new_ires = kzalloc(sizeof(*new_ires), GFP_KERNEL);
	if (new_ires == NULL) {
		*errp = -ENOMEM;
		return (NULL);
	}

	mtx_lock(&lkpi_irq_list_lock);
	for (;;) {
		found = NULL;
		list_for_each_entry(ires, &lkpi_irq_res_list, links) {
			if (ires->dev == dev && ires->rid == rid) {
				found = ires;
				break;
			}
		}
		if (found == NULL || !found->setting_up)
			break;
		msleep(found, &lkpi_irq_list_lock, 0, "lkpiirsu", 0);
	}
	if (found != NULL) {
		if (!found->shared || !shared) {
			mtx_unlock(&lkpi_irq_list_lock);
			kfree(new_ires);
			*errp = -EBUSY;
			return (NULL);
		}
		found->refcnt++;
		irqe->ires = found;
		list_add(&irqe->links, &dev->irqents);
		mtx_lock(&found->lock);
		list_add_tail(&irqe->res_links, &found->handlers);
		mtx_unlock(&found->lock);
		mtx_unlock(&lkpi_irq_list_lock);
		kfree(new_ires);
		return (found);
	}

	/*
	 * Link irqe onto new_ires->handlers and hold disable_depth = 1 across
	 * bus_setup_intr() so an early interrupt simply latches
	 * new_ires->pending = true until new_ires->setting_up is cleared and
	 * irqe is visible on dev->irqents.
	 */
	INIT_LIST_HEAD(&new_ires->handlers);
	new_ires->dev = dev;
	new_ires->rid = rid;
	new_ires->refcnt = 1;
	new_ires->disable_depth = 1;
	new_ires->shared = shared;
	new_ires->setting_up = true;
	mtx_init(&new_ires->lock, "lkpi_ires", NULL, MTX_DEF);
	TASK_INIT(&new_ires->resend_task, 0, lkpi_irq_resend_cb, new_ires);
	irqe->ires = new_ires;
	list_add_tail(&irqe->res_links, &new_ires->handlers);
	list_add(&new_ires->links, &lkpi_irq_res_list);
	mtx_unlock(&lkpi_irq_list_lock);

	resflags = RF_ACTIVE | (shared ? RF_SHAREABLE : 0);
	res = bus_alloc_resource_any(dev->bsddev, SYS_RES_IRQ, &rid, resflags);
	if (res == NULL) {
		error = ENXIO;
		goto fail;
	}
	new_ires->res = res;
	error = bus_setup_intr(dev->bsddev, res, INTR_TYPE_NET | INTR_MPSAFE,
	    NULL, lkpi_ires_intr, new_ires, &new_ires->tag);
	if (error != 0)
		goto fail;

	enqueue = false;
	have_aff = false;
	mtx_lock(&lkpi_irq_list_lock);
	aff = lkpi_irq_aff_find_locked(dev, rid);
	if (aff != NULL) {
		aff_mask = aff->mask;
		have_aff = true;
	}
	list_add(&irqe->links, &dev->irqents);
	new_ires->setting_up = false;
	wakeup(new_ires);
	mtx_lock(&new_ires->lock);
	KASSERT(new_ires->disable_depth > 0,
	    ("lkpi_irq_res_acquire: disable_depth underflow"));
	enqueue = lkpi_ires_enable_locked(new_ires);
	mtx_unlock(&new_ires->lock);
	if (enqueue)
		taskqueue_enqueue(lkpi_irq_tq, &new_ires->resend_task);
	mtx_unlock(&lkpi_irq_list_lock);

	if (have_aff)
		(void)intr_setaffinity(irq, CPU_WHICH_IRQ, &aff_mask);
	return (new_ires);

fail:
	list_del_init(&irqe->res_links);
	irqe->ires = NULL;
	mtx_lock(&lkpi_irq_list_lock);
	list_del(&new_ires->links);
	wakeup(new_ires);
	mtx_unlock(&lkpi_irq_list_lock);
	if (res != NULL)
		bus_release_resource(dev->bsddev, SYS_RES_IRQ, rid, res);
	mtx_destroy(&new_ires->lock);
	kfree(new_ires);
	*errp = -error;
	return (NULL);
}

static void
lkpi_irq_res_release(struct device *dev, struct lkpi_irq_res *ires)
{
	bool release_bus;

	if (ires == NULL)
		return;

	release_bus = false;
	mtx_lock(&lkpi_irq_list_lock);
	KASSERT(ires->refcnt > 0, ("lkpi_irq_res_release: refcnt underflow"));
	ires->refcnt--;
	if (ires->refcnt == 0) {
		list_del(&ires->links);
		while (ires->sync_waiters > 0)
			msleep(&ires->sync_waiters, &lkpi_irq_list_lock, 0,
			    "lkpiirsw", 0);
		release_bus = true;
	}
	mtx_unlock(&lkpi_irq_list_lock);

	if (release_bus) {
		if (ires->tag != NULL)
			bus_teardown_intr(dev->bsddev, ires->res, ires->tag);
		if (lkpi_irq_tq != NULL)
			taskqueue_drain(lkpi_irq_tq, &ires->resend_task);
		ires->intx_masked = false;
		bus_release_resource(dev->bsddev, SYS_RES_IRQ, ires->rid,
		    ires->res);
		mtx_destroy(&ires->lock);
		kfree(ires);
	}
}

static inline void
lkpi_irq_release(struct device *dev, struct irq_ent *irqe)
{
	struct lkpi_irq_res *ires;

	ires = irqe->ires;
	mtx_lock(&lkpi_irq_list_lock);
	if (!list_empty(&irqe->links))
		list_del_init(&irqe->links);
	mtx_unlock(&lkpi_irq_list_lock);

	mtx_lock(&ires->lock);
	irqe->tearing_down = true;
	while (irqe->running)
		msleep(irqe, &ires->lock, 0, "lkpiirq", 0);
	if (!list_empty(&irqe->res_links))
		list_del_init(&irqe->res_links);
	mtx_unlock(&ires->lock);

	lkpi_irq_res_release(dev, ires);
}

static void
lkpi_devm_irq_release(struct device *dev, void *p)
{
	struct irq_ent *irqe;

	if (dev == NULL || p == NULL)
		return;

	irqe = p;
	lkpi_irq_release(dev, irqe);
}

int
lkpi_request_irq(struct device *xdev, unsigned int irq,
    irq_handler_t handler, irq_handler_t thread_handler,
    unsigned long flags, const char *name __unused, void *arg)
{
	struct lkpi_irq_res *ires;
	struct irq_ent *irqe;
	struct device *dev;
	int error;
	int rid;

	if (handler == NULL) {
		if (thread_handler == NULL)
			return (-EINVAL);
		handler = lkpi_irq_default_primary_handler;
	}
	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL)
		return (-ENXIO);
	if (xdev != NULL && xdev != dev)
		return (-ENXIO);
	rid = lkpi_irq_rid(dev, irq);
	if (xdev != NULL)
		irqe = lkpi_devres_alloc(lkpi_devm_irq_release, sizeof(*irqe),
		    GFP_KERNEL | __GFP_ZERO);
	else
		irqe = kzalloc(sizeof(*irqe), GFP_KERNEL);
	if (irqe == NULL)
		return (-ENOMEM);
	INIT_LIST_HEAD(&irqe->links);
	INIT_LIST_HEAD(&irqe->res_links);
	irqe->dev = dev;
	irqe->arg = arg;
	irqe->handler = handler;
	irqe->thread_handler = thread_handler;
	irqe->irq = irq;

	error = 0;
	ires = lkpi_irq_res_acquire(dev, rid, irq, flags, irqe, &error);
	if (ires == NULL) {
		if (xdev != NULL)
			lkpi_devres_free(irqe);
		else
			kfree(irqe);
		return (error);
	}

	if (xdev != NULL)
		devres_add(xdev, irqe);

	return (0);
}

int
lkpi_enable_irq(unsigned int irq)
{
	struct lkpi_irq_res *ires;
	struct device *dev;
	int rid;
	bool enqueue, found;

	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL)
		return (-EINVAL);
	rid = lkpi_irq_rid(dev, irq);
	enqueue = false;
	found = false;

	mtx_lock(&lkpi_irq_list_lock);
	ires = lkpi_irq_res_find_locked(dev, rid);
	if (ires != NULL) {
		found = true;
		mtx_lock(&ires->lock);
		enqueue = lkpi_ires_enable_locked(ires);
		mtx_unlock(&ires->lock);
		if (enqueue)
			taskqueue_enqueue(lkpi_irq_tq, &ires->resend_task);
	}
	mtx_unlock(&lkpi_irq_list_lock);

	return (found ? 0 : -EINVAL);
}

void
lkpi_disable_irq_nosync(unsigned int irq)
{
	struct lkpi_irq_res *ires;
	struct device *dev;
	int rid;

	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL)
		return;
	rid = lkpi_irq_rid(dev, irq);

	mtx_lock(&lkpi_irq_list_lock);
	ires = lkpi_irq_res_find_locked(dev, rid);
	if (ires != NULL) {
		mtx_lock(&ires->lock);
		ires->disable_depth++;
		mtx_unlock(&ires->lock);
	}
	mtx_unlock(&lkpi_irq_list_lock);
}

static struct lkpi_irq_res *
lkpi_irq_res_get_sync(unsigned int irq)
{
	struct lkpi_irq_res *ires;
	struct device *dev;
	int rid;

	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL)
		return (NULL);
	rid = lkpi_irq_rid(dev, irq);

	mtx_lock(&lkpi_irq_list_lock);
	ires = lkpi_irq_res_find_locked(dev, rid);
	if (ires != NULL)
		ires->sync_waiters++;
	mtx_unlock(&lkpi_irq_list_lock);
	return (ires);
}

static void
lkpi_irq_res_put_sync(struct lkpi_irq_res *ires)
{
	mtx_lock(&lkpi_irq_list_lock);
	KASSERT(ires->sync_waiters > 0,
	    ("lkpi_irq_res_put_sync: sync_waiters underflow"));
	ires->sync_waiters--;
	if (ires->sync_waiters == 0)
		wakeup(&ires->sync_waiters);
	mtx_unlock(&lkpi_irq_list_lock);
}

void
lkpi_synchronize_irq(unsigned int irq)
{
	struct lkpi_irq_res *ires;

	_intr_drain(irq);
	/*
	 * lkpi_irq_tq is single-threaded, so if we are already running on it,
	 * no other resend_task can execute concurrently and draining would
	 * self-deadlock.
	 */
	if (lkpi_irq_tq != NULL && taskqueue_member(lkpi_irq_tq, curthread))
		return;

	ires = lkpi_irq_res_get_sync(irq);
	if (ires == NULL)
		return;

	if (lkpi_irq_tq != NULL)
		taskqueue_drain(lkpi_irq_tq, &ires->resend_task);
	mtx_lock(&ires->lock);
	while (ires->running)
		msleep(ires, &ires->lock, 0, "lkpisync", 0);
	mtx_unlock(&ires->lock);

	lkpi_irq_res_put_sync(ires);
}

void
lkpi_disable_irq(unsigned int irq)
{
	lkpi_disable_irq_nosync(irq);
	lkpi_synchronize_irq(irq);
}

int
lkpi_bind_irq_to_cpu(unsigned int irq, int cpu_id)
{
	struct lkpi_irq_res *ires;
	int error;

	ires = lkpi_irq_res_get_sync(irq);
	if (ires == NULL)
		return (-ENOENT);

	error = -bus_bind_intr(ires->dev->bsddev, ires->res, cpu_id);
	lkpi_irq_res_put_sync(ires);

	return (error);
}

/*
 * Set or clear an IRQ CPU affinity mask.  Linux drivers (e.g. ath11k in
 * single-MSI mode) may invoke irq_set_affinity_and_hint() after
 * pci_alloc_irq_vectors() but before request_irq(), and clear it with NULL
 * after free_irq().  FreeBSD intr_setaffinity() returns ESRCH until a handler
 * is registered, so persist the mask per (dev, rid) and apply it once
 * bus_setup_intr() attaches the interrupt event.
 */
int
lkpi_irq_set_affinity_hint(int vector, const cpumask_t *mask)
{
	struct lkpi_irq_aff *aff, *new_aff;
	struct device *dev;
	int error, rid;
	bool added;

	if (vector < 0)
		return (-EINVAL);

	dev = lkpi_pci_find_irq_dev((unsigned int)vector);
	if (dev != NULL) {
		rid = lkpi_irq_rid(dev, (unsigned int)vector);
		if (mask != NULL) {
			new_aff = lkpi_devres_alloc(lkpi_devm_irq_aff_release,
			    sizeof(*new_aff), GFP_KERNEL | __GFP_ZERO);
			if (new_aff == NULL)
				return (-ENOMEM);
			INIT_LIST_HEAD(&new_aff->links);
			new_aff->dev = dev;
			new_aff->rid = rid;
			new_aff->mask = *mask;

			added = false;
			mtx_lock(&lkpi_irq_list_lock);
			aff = lkpi_irq_aff_find_locked(dev, rid);
			if (aff != NULL) {
				aff->mask = *mask;
			} else {
				list_add(&new_aff->links, &lkpi_irq_aff_list);
				added = true;
			}
			mtx_unlock(&lkpi_irq_list_lock);

			if (added)
				devres_add(dev, new_aff);
			else
				lkpi_devres_free(new_aff);
		} else {
			mtx_lock(&lkpi_irq_list_lock);
			aff = lkpi_irq_aff_find_locked(dev, rid);
			if (aff != NULL)
				list_del_init(&aff->links);
			mtx_unlock(&lkpi_irq_list_lock);

			if (aff != NULL) {
				lkpi_devres_unlink(dev, aff);
				lkpi_devres_free(aff);
			}
		}
	}

	error = intr_setaffinity(vector, CPU_WHICH_IRQ,
	    mask != NULL ? mask : cpuset_root);
	if (error == ESRCH || error == EOPNOTSUPP)
		error = 0;

	return (-error);
}

static struct irq_ent *
lkpi_irq_detach(struct device *xdev, unsigned int irq, void *arg)
{
	struct irq_ent *irqe;
	struct device *dev;

	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL || (xdev != NULL && xdev != dev))
		return (NULL);
	mtx_lock(&lkpi_irq_list_lock);
	irqe = lkpi_irq_ent_locked(dev, irq, arg);
	if (irqe != NULL)
		list_del_init(&irqe->links);
	mtx_unlock(&lkpi_irq_list_lock);
	return (irqe);
}

void
lkpi_free_irq(unsigned int irq, void *device)
{
	struct irq_ent *irqe;

	irqe = lkpi_irq_detach(NULL, irq, device);
	if (irqe == NULL)
		return;
	lkpi_irq_release(irqe->dev, irqe);
	kfree(irqe);
}

void
lkpi_devm_free_irq(struct device *xdev, unsigned int irq, void *p)
{
	struct irq_ent *irqe;

	if (xdev == NULL)
		return;
	irqe = lkpi_irq_detach(xdev, irq, p);
	if (irqe == NULL)
		return;
	lkpi_devres_unlink(xdev, irqe);
	lkpi_irq_release(xdev, irqe);
	lkpi_devres_free(irqe);
}
