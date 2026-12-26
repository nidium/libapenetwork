/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <string.h>

#include "unittest.h"

#include <ape_pool.h>

TEST(Pool, Simple)
{
    ape_pool_t *pool;

    pool = NULL;

    pool = ape_new_pool(0, 2);
    EXPECT_TRUE(pool != NULL);
    EXPECT_TRUE(pool->next != NULL);
    EXPECT_TRUE(pool->next->next == NULL);
    EXPECT_TRUE(pool->prev == NULL);
    EXPECT_TRUE(pool == pool->next->prev);

    ape_destroy_pool(pool);
}

struct dummy_t {
    ape_pool_t pool;
    int a;
    char *b;
};
static struct dummy_t *Dummy_New(int a, const char *b)
{
    struct dummy_t *dummy;

    dummy    = (struct dummy_t *)malloc(sizeof(*dummy));
    dummy->a = a;
    dummy->b = strdup(b);

    return dummy;
}
static void Dummy_Delete(struct dummy_t *dummy)
{
    dummy->a = 0;
    free(dummy->b);
    dummy->b = NULL;
    free(dummy);
    dummy = NULL;
}

static void Dummy_Init(struct dummy_t *dummy)
{
    if (dummy) {
        dummy->a = 0;
        dummy->b = NULL;
    }
}

static void Dummy_Set(struct dummy_t *dummy, int a, const char *b)
{
    if (dummy) {
        dummy->a = a;
        if (dummy->b) {
            free(dummy->b);
            dummy->b = NULL;
        }
        dummy->b = strdup(b);
    }
}

static void Dummy_Clear(struct dummy_t *dummy)
{
    if (dummy) {
        dummy->a = 0;
        free(dummy->b);
        dummy->b = NULL;
    }
}

static void Dummy_Cleaner(ape_pool_t *pool, void *ctx)
{
    struct dummy_t *dummy;

    ctx = NULL;

    dummy = (struct dummy_t *)pool;
    Dummy_Clear(dummy);
}

TEST(Pool, allocate)
{
    ape_pool_t *pool;

    pool = ape_new_pool(sizeof(struct dummy_t), 2);
    Dummy_Init((struct dummy_t *)&pool->ptr.data);
    Dummy_Init((struct dummy_t *)&pool->next->ptr.data);
    Dummy_Set((struct dummy_t *)&pool->ptr.data, 1, "Nidium");
    Dummy_Set((struct dummy_t *)&pool->next->ptr.data, 2,
              "A new breed of browser");
    Dummy_Clear((struct dummy_t *)&pool->ptr.data);
    Dummy_Clear((struct dummy_t *)&pool->next->ptr.data);

    ape_destroy_pool(pool);
}

TEST(Pool, allocateAndClean)
{
    ape_pool_t *pool;

    pool = ape_new_pool(sizeof(struct dummy_t), 2);
    Dummy_Init((struct dummy_t *)&pool->ptr.data);
    Dummy_Init((struct dummy_t *)&pool->next->ptr.data);
    Dummy_Set((struct dummy_t *)&pool->ptr.data, 1, "Nidium");
    Dummy_Set((struct dummy_t *)&pool->next->ptr.data, 2,
              "A new breed of browser");

    ape_destroy_pool_with_cleaner(pool, Dummy_Cleaner, NULL);
}

TEST(Pool, stacked)
{
    ape_pool_list_t list;

    ape_init_pool_list(&list, 0, 10);
    EXPECT_EQ(list.size, sizeof(ape_pool_t));
    EXPECT_TRUE(list.head != NULL);
    EXPECT_TRUE(list.head == list.current);
    EXPECT_TRUE(list.head->prev == NULL);
    EXPECT_TRUE(list.queue->next == NULL);

    ape_destroy_pool(list.head);
}

TEST(Pool, grow)
{
    ape_pool_list_t *list;
    ape_pool_t *pool, *orgQueue;
    int n;

    n        = 2;
    list     = ape_new_pool_list(0, n);
    orgQueue = list->queue;
    pool = ape_grow_pool(list, 6);
    EXPECT_TRUE(pool != NULL);
    EXPECT_TRUE(list->queue != orgQueue);

    ape_destroy_pool_list(list);
}

TEST(Pool, headToQueue)
{
    ape_pool_list_t *list;
    ape_pool_t *orgHead, *orgCurrent, *newHead;

    list = ape_new_pool_list(0, 3);

    // go to the end
    orgHead    = list->head;
    orgCurrent = list->current;
    newHead = ape_pool_head_to_queue(list);
    EXPECT_TRUE(list->head == newHead);
    EXPECT_TRUE(list->queue == orgHead);
    EXPECT_TRUE(list->queue->next == NULL);
    EXPECT_TRUE(list->current == orgCurrent);

    ape_destroy_pool_list(list);
}

TEST(Pool, SimplePoolList)
{
    ape_pool_list_t *list;
    int n;

    for (n = 1; n < 33; n++) {
        list = NULL;
        list = ape_new_pool_list(0, n);
        EXPECT_TRUE(list != NULL);

        EXPECT_TRUE(list != NULL);
        EXPECT_TRUE(list->head != NULL);
        EXPECT_TRUE(list->head == list->current);
        EXPECT_TRUE(list->head->prev == NULL);
        EXPECT_TRUE(list->queue->next == NULL);

        ape_destroy_pool_list(list);
    }
}

