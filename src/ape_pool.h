/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_POOL_H
#define __APE_POOL_H

#include <stddef.h>
#include <stdint.h>

#define APE_POOL_ALLOC 0x01
#define APE_POOL_ALL_FLAGS APE_POOL_ALLOC

typedef struct _ape_pool {
    union {
        void *data;
        int fd;
    } ptr; /* public */
    struct _ape_pool *next;
    struct _ape_pool *prev;
    uint32_t flags;
} ape_pool_t;

typedef struct _ape_pool_list {
    ape_pool_t *head;
    ape_pool_t *queue;
    ape_pool_t *current;

    size_t size;
} ape_pool_list_t;

typedef void (*ape_pool_clean_callback)(ape_pool_t *, void *ctx);

#ifdef __cplusplus
extern "C" {
#endif

ape_pool_t *ape_new_pool(size_t size, size_t n);
ape_pool_list_t *ape_new_pool_list(size_t size, size_t n);
ape_pool_t *ape_grow_pool(ape_pool_list_t *list, size_t n);
ape_pool_t *ape_pool_head_to_queue(ape_pool_list_t *list);

void ape_init_pool_list(ape_pool_list_t *list, size_t size, size_t n);
void ape_destroy_pool(ape_pool_t *pool);
void ape_destroy_pool_with_cleaner(ape_pool_t *pool,
                                   ape_pool_clean_callback cleaner, void *ctx);
void ape_destroy_pool_list(ape_pool_list_t *list);
void ape_destroy_pool_list_with_cleaner(ape_pool_list_t *list,
                                        ape_pool_clean_callback cleaner,
                                        void *ctx);
#ifdef __cplusplus
}
#endif

#endif

