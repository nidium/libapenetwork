/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_buffer.h"

#include <stdlib.h>
#include <string.h>
#include "ape_common.h"

void buffer_init(buffer *b)
{
    b->data = NULL;
    b->size = 0;
    b->used = 0;
}

buffer *buffer_new(size_t size)
{
    buffer *b = malloc(sizeof(*b));

    buffer_init(b);
    if (size) {
        buffer_prepare(b, size);
    }

    return b;
}

void buffer_delete(buffer *b)
{
    free(b->data);
    buffer_init(b);
}

void buffer_destroy(buffer *b)
{
    if (b != NULL) {
        buffer_delete(b);
        free(b);
    }
}

void buffer_prepare(buffer *b, size_t size)
{
    if (b->size == 0) {
        b->size = size;
        b->used = 0;
        b->data = malloc(b->size);
    } else if (b->used + size > b->size) {
        /*
            Grow by half at least : appending in a loop then copies the
            data a constant number of times, not once per call.
        */
        size_t needed = b->used + ape_max(size, 1);
        size_t grown  = b->size + b->size / 2;

        b->size = ape_max(needed, grown);
        b->data = realloc(b->data, b->size);
    }
}

void buffer_append_data(buffer *b, const unsigned char *data, size_t size)
{
    if (!size) {
        return;
    }

    buffer_prepare(b, size + 1);
    memcpy(b->data + b->used, data, size);
    b->used += size;
    b->data[b->used] = '\0';
}

void buffer_append_char(buffer *b, const unsigned char data)
{
    buffer_append_data(b, &data, 1);
}

void buffer_append_string(buffer *b, const char *string)
{
    buffer_append_string_n(b, string, strlen(string));
}

void buffer_append_string_n(buffer *b, const char *string, size_t length)
{
    /* An empty one makes an empty string of an empty buffer */
    buffer_prepare(b, length + 1);
    memcpy(b->data + b->used, string, length);
    b->used += length;
    b->data[b->used] = '\0';
}
