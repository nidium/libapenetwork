/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_hash.h>

#define KEY1 "1234567890123456"
#define KEY2 "2345678901234567"

/* Declared by libapenetwork (C) */
extern "C" {
unsigned long _ape_seed = 31415961;
}

TEST(Hash, MurmurHash)
{
    unsigned int hash;

    hash = MurmurHash2(KEY1, strlen(KEY1), _ape_seed);
    EXPECT_EQ(hash, 2247823904);
    hash = MurmurHash2(KEY2, strlen(KEY2), _ape_seed);
    EXPECT_EQ(hash, 282487095);
}

TEST(Hash, Hashstr)
{
    uint32_t hash;

    hash = ape_hash_str(KEY1, strlen(KEY1), 12);
    EXPECT_EQ(hash, 8);
    hash = ape_hash_str(KEY2, strlen(KEY2), 12);
    EXPECT_EQ(hash, 3);
}

TEST(Hash, HashTableSimple)
{
    uint32_t value;
    ape_htable_t *table = NULL;

    table = hashtbl_init(APE_HASH_INT);
    EXPECT_TRUE(table != NULL);

    hashtbl_append_val32(table, KEY1, strlen(KEY1), 123456);
    value = hashtbl_seek_val32(table, KEY1, strlen(KEY1));
    EXPECT_EQ(value, 123456);

    hashtbl_append_val32(table, KEY2, strlen(KEY2), 234567);
    value = hashtbl_seek_val32(table, KEY2, strlen(KEY2));
    EXPECT_EQ(value, 234567);

    hashtbl_erase(table, KEY2, strlen(KEY2));
    value = hashtbl_seek_val32(table, KEY2, strlen(KEY2));
    EXPECT_EQ(value, 0);

    hashtbl_erase(table, KEY1, strlen(KEY1));
    value = hashtbl_seek_val32(table, KEY1, strlen(KEY1));
    EXPECT_EQ(value, 0);

    hashtbl_free(table);
}

struct dummy_t {
    int a;
};

struct dummy_t *Dummy_New(int a)
{
    struct dummy_t *dummy;
    dummy    = (struct dummy_t *)malloc(sizeof(*dummy));
    dummy->a = a;
    return dummy;
}

void Dummy_Delete(ape_htable_item_t *item)
{
    struct dummy_t *dummy;

    dummy = (struct dummy_t *)item->content.addrs;

    free(dummy);
}

TEST(Hash, HashTableKey64)
{
    struct dummy_t *value;
    ape_htable_t *table = NULL;

    table = hashtbl_init(APE_HASH_STR);
    EXPECT_TRUE(table != NULL);

    hashtbl_set_cleaner(table, Dummy_Delete);

    value = Dummy_New(123456);
    hashtbl_append64(table, 123, value);
    value = (struct dummy_t *)hashtbl_seek64(table, 123);
    EXPECT_EQ(value->a, 123456);

    value = Dummy_New(234567);
    hashtbl_append64(table, 122, value);
    value = (struct dummy_t *)hashtbl_seek64(table, 122);
    EXPECT_EQ(value->a, 234567);


    hashtbl_erase64(table, 123);
    value = (struct dummy_t *)hashtbl_seek64(table, 123);
    EXPECT_TRUE(value == NULL);

    hashtbl_erase64(table, 122);
    value = (struct dummy_t *)hashtbl_seek64(table, 122);
    EXPECT_TRUE(value == NULL);

    hashtbl_free(table);
}


TEST(Hash, HashTableStr)
{
    struct dummy_t *value;
    ape_htable_t *table = NULL;

    table = hashtbl_init_with_size(APE_HASH_STR, 1);
    EXPECT_TRUE(table != NULL);

    hashtbl_set_cleaner(table, Dummy_Delete);

    value = Dummy_New(123456);
    hashtbl_append(table, KEY1, strlen(KEY1), value);
    value = (struct dummy_t *)hashtbl_seek(table, KEY1, strlen(KEY1));
    EXPECT_EQ(value->a, 123456);

    value = Dummy_New(234567);
    hashtbl_append(table, KEY2, strlen(KEY2), value);
    value = (struct dummy_t *)hashtbl_seek(table, KEY2, strlen(KEY2));
    EXPECT_EQ(value->a, 234567);


    hashtbl_erase(table, KEY1, strlen(KEY1));
    value = (struct dummy_t *)hashtbl_seek(table, KEY1, strlen(KEY1));
    EXPECT_TRUE(value == NULL);

    hashtbl_erase(table, KEY2, strlen(KEY2));
    value = (struct dummy_t *)hashtbl_seek(table, KEY2, strlen(KEY2));
    EXPECT_TRUE(value == NULL);

    hashtbl_free(table);
}

#undef KEY1
#undef KEY2

static int g_hash_cleaned = 0;
static void *g_hash_last_cleaned = NULL;

static void Counting_Delete(ape_htable_item_t *item)
{
    g_hash_cleaned++;
    g_hash_last_cleaned = item->content.addrs;
}

/*
    Keys are compared as they are hashed, with their case : until 2026-12-20
    "Load" and "load" were one key when they fell in the same bucket, two
    otherwise (a table of one bucket puts them in the same one)
*/
TEST(Hash, KeysKeepTheirCase)
{
    ape_htable_t *table = hashtbl_init_with_size(APE_HASH_STR, 1);
    int lower = 1, upper = 2;

    hashtbl_append(table, "load", 4, &lower);
    hashtbl_append(table, "Load", 4, &upper);

    EXPECT_EQ(hashtbl_seek(table, "load", 4), &lower);
    EXPECT_EQ(hashtbl_seek(table, "Load", 4), &upper);

    hashtbl_free(table);
}

/*
    A key given again replaces its value : with a cleaner, the value replaced
    is the one cleaned, not the new one (until 2026-12-20 the new value was
    cleaned and kept, the old one leaked)
*/
TEST(Hash, ReplacedValueIsCleaned)
{
    int first = 1, second = 2, third = 3;

    for (int type = 0; type < 2; type++) {
        ape_htable_t *table = hashtbl_init(type ? APE_HASH_STR : APE_HASH_INT);

        hashtbl_set_cleaner(table, Counting_Delete);
        g_hash_cleaned = 0;

        if (type) {
            hashtbl_append(table, "replaced", 8, &first);
            hashtbl_append(table, "replaced", 8, &second);
            EXPECT_EQ(hashtbl_seek(table, "replaced", 8), &second);
        } else {
            hashtbl_append64(table, 42, &first);
            hashtbl_append64(table, 42, &second);
            EXPECT_EQ(hashtbl_seek64(table, 42), &second);
        }

        EXPECT_EQ(g_hash_cleaned, 1);
        EXPECT_EQ(g_hash_last_cleaned, &first);

        /* The same value again : nothing to clean */
        if (type) {
            hashtbl_append(table, "replaced", 8, &second);
        } else {
            hashtbl_append64(table, 42, &second);
        }
        EXPECT_EQ(g_hash_cleaned, 1);

        (void)third;
        hashtbl_free(table);
        EXPECT_EQ(g_hash_cleaned, 2);
        EXPECT_EQ(g_hash_last_cleaned, &second);
    }
}
