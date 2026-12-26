/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <string.h>

#include "unittest.h"

#include <ape_buffer.h>

TEST(Buffer, Simple)
{
    buffer *buf = NULL;

    buf = buffer_new(8);
    EXPECT_TRUE(buf != NULL);
    EXPECT_EQ(buf->used, 0);
    EXPECT_EQ(buf->size, 8);

    buffer_delete(buf);
    EXPECT_EQ(buf->used, 0);
    buffer_destroy(buf);
}

TEST(Buffer, Init)
{
    buffer buf;

    buffer_init(&buf);

    EXPECT_TRUE(buf.data == NULL);
    EXPECT_EQ(buf.used, 0);
    EXPECT_EQ(buf.size, 0);
}

TEST(Buffer, Append)
{
    char *text;
    buffer *buf;

    buf = buffer_new(8);
    buffer_prepare(buf, 2);
    EXPECT_EQ(buf->size, 8);

    // Grows by half, or to what is asked if it's more
    buffer_prepare(buf, 10);
    EXPECT_EQ(buf->size, 12);

    buffer_prepare(buf, 20);
    EXPECT_EQ(buf->size, 20);

    buffer_append_string(buf, "Hello");
    EXPECT_EQ(buf->used, 5);

    buffer_append_char(buf, ' ');
    EXPECT_TRUE(strncmp((char *)buf->data, "Hello ", buf->used) == 0);

    text = strdup("WORLD");
    buffer_append_data(buf, (unsigned char *)text, strlen(text));
    EXPECT_TRUE(strncmp((char *)buf->data, "Hello WORLD", buf->used) == 0);
    free(text);

    text = strdup("\nWORLD\n...");
    buffer_append_string_n(buf, text, 6);
    EXPECT_TRUE(strncmp((char *)buf->data, "Hello WORLD\nWORLD", buf->used)
                == 0);
    free(text);

    buffer_destroy(buf);
}

// Appending in a loop reallocates a logarithmic number of times
TEST(Buffer, Growth)
{
    buffer *buf = buffer_new(16);
    int reallocs = 0;
    size_t size  = buf->size;

    for (int i = 0; i < 100000; i++) {
        buffer_append_data(buf, (const unsigned char *)"0123456789", 10);

        if (buf->size != size) {
            size = buf->size;
            reallocs++;
        }
    }

    EXPECT_EQ(buf->used, 1000000u);
    EXPECT_LT(reallocs, 40);
    EXPECT_LE(buf->size, buf->used + buf->used / 2 + 16);
    EXPECT_TRUE(memcmp(buf->data + 999990, "0123456789", 10) == 0);

    buffer_destroy(buf);
}
