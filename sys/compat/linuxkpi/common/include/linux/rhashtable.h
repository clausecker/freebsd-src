/*-
 * Copyright (c) 2023 Bjoern A. Zeeb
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

#ifndef	_LINUXKPI_LINUX_RHASHTABLE_H
#define	_LINUXKPI_LINUX_RHASHTABLE_H

#include <sys/param.h>
#include <sys/lock.h>
#include <sys/mutex.h>

#include <linux/err.h>
#include <linux/errno.h>
#include <linux/jhash.h>
#include <linux/kernel.h>
#include <linux/slab.h>

struct rhash_head {
	struct rhash_head	*next;
};

struct rhashtable_params {
	uint16_t	head_offset;
	uint16_t	key_len;
	uint16_t	key_offset;
	uint16_t	nelem_hint;
	bool		automatic_shrinking;
};

struct rhashtable {
	struct mtx			lock;
	struct rhash_head		**buckets;
	uint32_t			nbuckets;
};

static inline void *
lkpi_rht_find_locked(struct rhashtable *rht, uint32_t b, const void *key,
    const struct rhashtable_params params)
{
	struct rhash_head *cur;
	char *obj;

	mtx_assert(&rht->lock, MA_OWNED);
	for (cur = rht->buckets[b]; cur != NULL; cur = cur->next) {
		obj = (char *)cur - params.head_offset;
		if (memcmp(obj + params.key_offset, key, params.key_len) == 0)
			return (obj);
	}
	return (NULL);
}

static inline int
rhashtable_init(struct rhashtable *rht,
    const struct rhashtable_params *params)
{
	uint32_t hint, nbuckets;

	if (rht == NULL)
		return (-EINVAL);
	rht->buckets = NULL;
	rht->nbuckets = 0;
	if (params == NULL || params->key_len == 0)
		return (-EINVAL);

	hint = clamp_t(uint32_t, (uint32_t)params->nelem_hint * 2, 64, 4096);
	nbuckets = roundup_pow_of_two(hint);

	rht->buckets = kcalloc(nbuckets, sizeof(*rht->buckets), GFP_KERNEL);
	if (rht->buckets == NULL)
		return (-ENOMEM);

	rht->nbuckets = nbuckets;
	mtx_init(&rht->lock, "lkpi_rht", NULL, MTX_DEF | MTX_NEW);
	return (0);
}

static inline void
rhashtable_destroy(struct rhashtable *rht)
{
	if (rht == NULL || rht->buckets == NULL)
		return;
	kfree(rht->buckets);
	rht->buckets = NULL;
	rht->nbuckets = 0;
	mtx_destroy(&rht->lock);
}

static inline void *
rhashtable_lookup_fast(struct rhashtable *rht, const void *key,
    const struct rhashtable_params params)
{
	void *obj;
	uint32_t b;

	if (rht == NULL || rht->buckets == NULL || key == NULL)
		return (NULL);

	b = jhash(key, params.key_len, 0) & (rht->nbuckets - 1);
	mtx_lock(&rht->lock);
	obj = lkpi_rht_find_locked(rht, b, key, params);
	mtx_unlock(&rht->lock);
	return (obj);
}

static inline void *
rhashtable_lookup_get_insert_fast(struct rhashtable *rht,
    struct rhash_head *obj, const struct rhashtable_params params)
{
	void *existing;
	char *new_obj;
	const void *key;
	uint32_t b;

	if (rht == NULL || rht->buckets == NULL || obj == NULL)
		return (ERR_PTR(-EINVAL));

	new_obj = (char *)obj - params.head_offset;
	key = new_obj + params.key_offset;
	b = jhash(key, params.key_len, 0) & (rht->nbuckets - 1);

	mtx_lock(&rht->lock);
	existing = lkpi_rht_find_locked(rht, b, key, params);
	if (existing != NULL) {
		mtx_unlock(&rht->lock);
		return (existing);
	}
	obj->next = rht->buckets[b];
	rht->buckets[b] = obj;
	mtx_unlock(&rht->lock);
	return (NULL);
}

static inline int
rhashtable_remove_fast(struct rhashtable *rht,
    struct rhash_head *obj, const struct rhashtable_params params)
{
	struct rhash_head **pp;
	char *target;
	const void *key;
	uint32_t b;

	if (rht == NULL || rht->buckets == NULL || obj == NULL)
		return (-EINVAL);

	target = (char *)obj - params.head_offset;
	key = target + params.key_offset;
	b = jhash(key, params.key_len, 0) & (rht->nbuckets - 1);

	mtx_lock(&rht->lock);
	for (pp = &rht->buckets[b]; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == obj) {
			*pp = obj->next;
			obj->next = NULL;
			mtx_unlock(&rht->lock);
			return (0);
		}
	}
	mtx_unlock(&rht->lock);
	return (-ENOENT);
}

#endif	/* _LINUXKPI_LINUX_RHASHTABLE_H */
