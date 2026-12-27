/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Minimal host stub for <zephyr/sys/dlist.h> used by standalone sof-logger builds.
 */

#ifndef __SOF_LOGGER_ZEPHYR_SYS_DLIST_H__
#define __SOF_LOGGER_ZEPHYR_SYS_DLIST_H__

#include <stdbool.h>
#include <stddef.h>

struct _dnode {
	union {
		struct _dnode *head;
		struct _dnode *next;
	};
	union {
		struct _dnode *tail;
		struct _dnode *prev;
	};
};

typedef struct _dnode sys_dlist_t;
typedef struct _dnode sys_dnode_t;

static inline void sys_dlist_init(sys_dlist_t *list)
{
	list->head = (sys_dnode_t *)list;
	list->tail = (sys_dnode_t *)list;
}

static inline bool sys_dlist_is_empty(const sys_dlist_t *list)
{
	return list->head == list;
}

static inline sys_dnode_t *sys_dlist_peek_head(const sys_dlist_t *list)
{
	return sys_dlist_is_empty(list) ? NULL : list->head;
}

static inline sys_dnode_t *sys_dlist_peek_next_no_check(const sys_dlist_t *list,
							const sys_dnode_t *node)
{
	return (node == list->tail) ? NULL : node->next;
}

static inline sys_dnode_t *sys_dlist_peek_next(const sys_dlist_t *list,
					       const sys_dnode_t *node)
{
	return (node != NULL) ? sys_dlist_peek_next_no_check(list, node) : NULL;
}

static inline void sys_dlist_append(sys_dlist_t *list, sys_dnode_t *node)
{
	sys_dnode_t *const tail = list->tail;

	node->next = list;
	node->prev = tail;
	tail->next = node;
	list->tail = node;
}

#define SYS_DLIST_FOR_EACH_NODE(__dl, __dn)				\
	for ((__dn) = sys_dlist_peek_head(__dl); (__dn) != NULL;	\
	     (__dn) = sys_dlist_peek_next(__dl, __dn))

#define SYS_DLIST_FOR_EACH_NODE_SAFE(__dl, __dn, __dns)			\
	for ((__dn) = sys_dlist_peek_head(__dl),			\
		     (__dns) = sys_dlist_peek_next((__dl), (__dn));	\
	     (__dn) != NULL; (__dn) = (__dns),				\
		     (__dns) = sys_dlist_peek_next(__dl, __dn))

#endif /* __SOF_LOGGER_ZEPHYR_SYS_DLIST_H__ */
