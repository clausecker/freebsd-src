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

struct lkpi_irq_res {
	struct list_head	links;
	struct list_head	handlers;
	struct device		*dev;
	struct resource		*res;
	void			*tag;
	struct mtx		lock;
	uint64_t		pass_gen;
	int			rid;
	u_int			refcnt;
	uint32_t		sync_waiters;
	bool			shared;
	bool			setting_up;
	bool			running;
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

static struct mtx lkpi_irq_list_lock;
MTX_SYSINIT(lkpi_irq_list_lock, &lkpi_irq_list_lock, "lkpi_irq_list", MTX_DEF);
static LIST_HEAD(lkpi_irq_res_list);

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

/*
 * Dispatch all Linux IRQ handlers (and optional threaded handlers) attached
 * to an IRQ resource in a single pass, matching Linux's
 * __handle_irq_event_percpu().
 */
static void
lkpi_ires_dispatch(struct lkpi_irq_res *ires)
{
	struct irq_ent *found, *irqe;
	uint64_t pass;

	mtx_lock(&ires->lock);
	if (ires->running) {
		mtx_unlock(&ires->lock);
		return;
	}
	ires->running = true;
	pass = ++ires->pass_gen;
	for (;;) {
		found = NULL;
		list_for_each_entry(irqe, &ires->handlers, res_links) {
			if (!irqe->tearing_down && irqe->pass_gen < pass) {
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
	ires->running = false;
	wakeup(ires);
	mtx_unlock(&ires->lock);
}

static void
lkpi_ires_intr(void *arg)
{
	if (linux_set_current_flags(curthread, M_NOWAIT) == 0)
		lkpi_ires_dispatch(arg);
}

static struct lkpi_irq_res *
lkpi_irq_res_acquire(struct device *dev, int rid, unsigned int irq __unused,
    unsigned long flags, struct irq_ent *irqe, int *errp)
{
	struct lkpi_irq_res *found, *ires, *new_ires;
	struct resource *res;
	unsigned int resflags;
	int error;
	bool shared;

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
	INIT_LIST_HEAD(&new_ires->handlers);
	new_ires->dev = dev;
	new_ires->rid = rid;
	new_ires->refcnt = 1;
	new_ires->shared = shared;
	new_ires->setting_up = true;
	mtx_init(&new_ires->lock, "lkpi_ires", NULL, MTX_DEF);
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

	mtx_lock(&lkpi_irq_list_lock);
	list_add(&irqe->links, &dev->irqents);
	new_ires->setting_up = false;
	wakeup(new_ires);
	mtx_unlock(&lkpi_irq_list_lock);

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
	bool found;

	dev = lkpi_pci_find_irq_dev(irq);
	if (dev == NULL)
		return (-EINVAL);
	rid = lkpi_irq_rid(dev, irq);
	mtx_lock(&lkpi_irq_list_lock);
	ires = lkpi_irq_res_find_locked(dev, rid);
	found = (ires != NULL);
	mtx_unlock(&lkpi_irq_list_lock);
	return (found ? 0 : -EINVAL);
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
	ires = lkpi_irq_res_get_sync(irq);
	if (ires == NULL)
		return;

	mtx_lock(&ires->lock);
	while (ires->running)
		msleep(ires, &ires->lock, 0, "lkpisync", 0);
	mtx_unlock(&ires->lock);

	lkpi_irq_res_put_sync(ires);
}

void
lkpi_disable_irq(unsigned int irq)
{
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
