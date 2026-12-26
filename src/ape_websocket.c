/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_websocket.h"

#include "ape_socket.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <arpa/inet.h>
#endif

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

enum {
    WS_FRAME_CONTINUATION = 0x0,
    WS_FRAME_TEXT         = 0x1,
    WS_FRAME_BINARY       = 0x2,
    WS_CTRL_FRAME_CLOSE = 0x8,
    WS_CTRL_FRAME_PING  = 0x9,
    WS_CTRL_FRAME_PONG  = 0xA
};

/* The most a control frame can have (RFC 6455, 5.5) */
#define WS_CTRL_MAX_PAYLOAD 125

/* Why a connection is closed (RFC 6455, 7.4.1) */
enum {
    WS_CLOSE_PROTOCOL_ERROR = 1002,
    WS_CLOSE_INVALID_DATA   = 1007, /* A text that isn't UTF-8 */
    WS_CLOSE_TOO_BIG        = 1009
};

static void ape_ws_send_frame(websocket_state *state, int opcode,
                              const unsigned char *payload, size_t len);

/* What a client masks a frame with */
static uint32_t ape_ws_random_mask(void)
{
    uint32_t ret = 0;

    RAND_bytes((unsigned char *)&ret, sizeof(ret));

    return ret;
}

/*
    UTF-8 as it comes, cut anywhere : |*state| goes from one call to the next,
    and is 0 when no character is waiting for its end. Returns 0 if it's
    invalid (the forms that are too long and the surrogates are).

    The state is what the next byte can be : how many are still to come, and
    the range of the next one, which only the first byte of a character
    narrows.
*/
#define WS_UTF8_STATE(left, low, high) ((left) << 16 | (low) << 8 | (high))

static int ape_ws_utf8(uint32_t *state, const unsigned char *data, size_t len)
{
    uint32_t st = *state;
    size_t i    = 0;

    while (i < len) {
        unsigned char c = data[i];

        if (st != 0) {
            if (c < ((st >> 8) & 0xFF) || c > (st & 0xFF)) {
                return 0;
            }
            st = (st >> 16) > 1 ? WS_UTF8_STATE((st >> 16) - 1, 0x80, 0xBF) : 0;
            i++;
            continue;
        }

        if (c < 0x80) {
            uint64_t word;

            /* ASCII, most often */
            while (len - i >= sizeof(word)) {
                memcpy(&word, data + i, sizeof(word));
                if (word & 0x8080808080808080ULL) {
                    break;
                }
                i += sizeof(word);
            }
            while (i < len && data[i] < 0x80) {
                i++;
            }
            continue;
        }

        if (c >= 0xC2 && c <= 0xDF) {
            st = WS_UTF8_STATE(1, 0x80, 0xBF);
        } else if (c >= 0xE0 && c <= 0xEF) {
            st = WS_UTF8_STATE(2, c == 0xE0 ? 0xA0 : 0x80, c == 0xED ? 0x9F : 0xBF);
        } else if (c >= 0xF0 && c <= 0xF4) {
            st = WS_UTF8_STATE(3, c == 0xF0 ? 0x90 : 0x80, c == 0xF4 ? 0x8F : 0xBF);
        } else {
            return 0;
        }
        i++;
    }

    *state = st;

    return 1;
}

/* What the payload of a close frame has wrong : a code to close with, or 0 */
static int ape_ws_check_close(const unsigned char *payload, size_t len)
{
    uint32_t utf8 = 0;
    int code;

    if (len == 0) {
        return 0;
    }
    if (len == 1) {
        return WS_CLOSE_PROTOCOL_ERROR;
    }

    code = payload[0] << 8 | payload[1];

    /* 1004, 1005, 1006 and 1015 are never sent, 3000 to 4999 are free */
    if (!((code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014)
          || (code >= 3000 && code <= 4999))) {
        return WS_CLOSE_PROTOCOL_ERROR;
    }

    if (!ape_ws_utf8(&utf8, payload + 2, len - 2) || utf8 != 0) {
        return WS_CLOSE_INVALID_DATA;
    }

    return 0;
}

void ape_ws_init(websocket_state *state, int isclient)
{
    state->socket     = NULL;
    state->step       = WS_STEP_START;
    state->data       = NULL;
    state->data_size  = 0;

    state->message        = NULL;
    state->message_len    = 0;
    state->message_opcode = 0;
    state->utf8           = 0;
    state->key.pos    = 0;
    state->close_sent = 0;
    state->is_client  = isclient;

    state->frame_payload.start           = 0;
    state->frame_payload.extended_length = 0;
    state->frame_pos                     = 0;
    state->data_inkey                    = 0;
}

static void ape_ws_drop_message(websocket_state *state)
{
    free(state->message);

    state->message        = NULL;
    state->message_len    = 0;
    state->message_opcode = 0;
}

void ape_ws_release(websocket_state *state)
{
    free(state->data);
    state->data      = NULL;
    state->data_size = 0;

    ape_ws_drop_message(state);
}

char *ape_ws_compute_key(const char *key, unsigned int key_len)
{
    unsigned char digest[20];
    char out[128];
    char *b64;

    if (key_len > 32) {
        return NULL;
    }

    memcpy(out, key, key_len);
    memcpy(out + key_len, WS_GUID, sizeof(WS_GUID) - 1);

    SHA1((unsigned char *)out, (sizeof(WS_GUID) - 1) + key_len, digest);

    /* 28 characters for 20 bytes, and the final 0 */
    if ((b64 = malloc(32)) == NULL) {
        return NULL;
    }

    EVP_EncodeBlock((unsigned char *)b64, digest, sizeof(digest));

    return b64; /* must be released */
}

/* What a socket does of data it was given, when it isn't the one written */
static void ape_ws_release_data(unsigned char *data,
                                ape_socket_data_autorelease data_type)
{
    if (data_type == APE_DATA_AUTORELEASE) {
        free(data);
    }
}

void ape_ws_write(websocket_state *state, unsigned char *data, size_t len,
                  int binary, ape_socket_data_autorelease data_type)
{
    unsigned char payload_head[32] = { 0x80 | (binary ? 0x02 : 0x01) };
    size_t payload_length          = 0;
    ape_socket *socket_client      = state->socket;
    unsigned char *masked          = NULL;
    uint32_t cipherKey             = 0;

    if (state->is_client /* Masking */ && socket_client != NULL) {
        const uint8_t *key;

        /*
            Masked in a copy, made before anything is written : the data is
            the one of the caller, which must find it as it was.
        */
        if ((masked = malloc(len ? len : 1)) == NULL) {
            ape_ws_release_data(data, data_type);
            return;
        }

        cipherKey = ape_ws_random_mask();
        key       = (const uint8_t *)&cipherKey;

        for (size_t i = 0; i < len; i++) {
            masked[i] = data[i] ^ key[i % 4];
        }
    }

    if (len <= 125) {
        payload_head[1] = (unsigned char)len & 0x7F;

        payload_length = 2;
    } else if (len <= 65535) {
        unsigned short int s = htons(len);
        payload_head[1] = 126;
        memcpy(&payload_head[2], &s, 2);

        payload_length = 4;

    } else {
        payload_head[1] = 127;

        for (int i = 0; i < 8; i++) {
            payload_head[2 + i] = (unsigned char)((uint64_t)len >> (56 - i * 8));
        }

        payload_length = 10;
    }

    if (state->is_client) {
        /* MASK bit */
        payload_head[1] |= 0x80;
    }

    APE_socket_cork(socket_client);
    APE_socket_write(socket_client, payload_head, payload_length,
                     APE_DATA_COPY);

    if (masked != NULL) {
        APE_socket_write(socket_client, &cipherKey, sizeof(uint32_t),
                         APE_DATA_COPY);
        /* The socket frees the copy, and the data if it was given to it */
        APE_socket_write(socket_client, masked, len, APE_DATA_AUTORELEASE);
        ape_ws_release_data(data, data_type);
    } else {
        APE_socket_write(socket_client, data, len, data_type);
    }
    APE_socket_uncork(socket_client);
}

static void ape_ws_close_with(websocket_state *state,
                              const unsigned char *payload, size_t len);

void ape_ws_close(websocket_state *state)
{
    ape_ws_close_with(state, NULL, 0);
}

static void ape_ws_close_with(websocket_state *state,
                              const unsigned char *payload, size_t len)
{
    if (state->socket == NULL) {
        return;
    }

    ape_ws_send_frame(state, WS_CTRL_FRAME_CLOSE, payload, len);

    /*
        We delay the shutdown to avoid an
        active close (leading to TIME_WAIT state) and give a chance
        to the other end to close first.

        Since we want a server to have fewer
        TIME_WAIT socket, we're closing later.
    */
    APE_socket_shutdown_delay(state->socket, state->is_client ? 500 : 2000);
}

void ape_ws_ping(websocket_state *state)
{
    ape_ws_send_frame(state, WS_CTRL_FRAME_PING, NULL, 0);
}

/* A control frame, with at most WS_CTRL_MAX_PAYLOAD bytes */
static void ape_ws_send_frame(websocket_state *state, int opcode,
                              const unsigned char *payload, size_t len)
{
    /* No socket : the connection isn't made yet, or is gone */
    if (state->close_sent || state->socket == NULL) {
        return;
    }

    /* 0x80 == FIN frame (no continuation frame) */
    unsigned char frame[2 + 4 + WS_CTRL_MAX_PAYLOAD] = { 0x80 | opcode, len };
    size_t pos = 2;

    if (opcode == WS_CTRL_FRAME_CLOSE) {
        state->close_sent = 1;
    }

    if (state->is_client /* Masking */) {
        uint32_t cipherKey = ape_ws_random_mask();

        frame[1] |= 0x80;
        memcpy(frame + pos, &cipherKey, sizeof(cipherKey));
        pos += sizeof(cipherKey);
    }

    for (size_t i = 0; i < len; i++) {
        frame[pos + i] = state->is_client ? payload[i] ^ frame[2 + i % 4]
                                          : payload[i];
    }

    APE_socket_write(state->socket, frame, pos + len, APE_DATA_COPY);
}

static void ape_ws_reset_frame_state(websocket_state *websocket)
{
    websocket->step                          = WS_STEP_START;
    websocket->frame_pos                     = 0;
    websocket->frame_payload.extended_length = 0;
    websocket->key.pos                       = 0;

    if (websocket->data) {
        free(websocket->data);
        websocket->data      = NULL;
        websocket->data_size = 0;
    }
}

/*
    The frame can't be accepted : close the connection and ignore what
    the other end still sends.
*/
static int ape_ws_refuse_frame(websocket_state *websocket, int code)
{
    const unsigned char payload[2] = { code >> 8, code & 0xFF };

    ape_ws_close_with(websocket, payload, sizeof(payload));

    ape_ws_release(websocket);

    websocket->step = WS_STEP_END;

    return 0;
}

/*
    Adds the frame that ends to the message it continues.
    Returns 0 if it can't be.
*/
static int ape_ws_append_to_message(websocket_state *websocket)
{
    size_t len = websocket->data_inkey;
    unsigned char *message;

    if (len == 0) {
        return 1;
    }

    if (len > APE_WS_MAX_PAYLOAD_SIZE - websocket->message_len) {
        return 0;
    }

    message = realloc(websocket->message, websocket->message_len + len + 1);
    if (message == NULL) {
        return 0;
    }

    memcpy(message + websocket->message_len, websocket->data, len);

    websocket->message      = message;
    websocket->message_len += len;

    message[websocket->message_len] = '\0';

    return 1;
}

/* The last frame of a message came : the message is given as one frame is */
static void ape_ws_deliver_message(websocket_state *websocket)
{
    unsigned char *message = websocket->message;
    size_t len             = websocket->message_len;
    int binary             = websocket->message_opcode == WS_FRAME_BINARY;

    /* Nothing of it is in the state while the callback runs */
    websocket->message        = NULL;
    websocket->message_len    = 0;
    websocket->message_opcode = 0;

    /* A message of empty frames : an empty one, as a frame without data */
    websocket->on_frame(websocket, message ? message : (const unsigned char *)"",
                        len, binary);

    free(message);
}

static int ape_ws_process_end_message(websocket_state *websocket);

/*
    The first byte of a frame : no extension gives a meaning to its reserved
    bits, and what a frame can be depends on the message that is open.
*/
static int ape_ws_check_start(websocket_state *websocket)
{
    unsigned char start = websocket->frame_payload.start;
    int fin             = start & 0x80;

    if (start & 0x70) {
        return 0;
    }

    switch (start & 0x0F) {
        case WS_CTRL_FRAME_CLOSE:
        case WS_CTRL_FRAME_PING:
        case WS_CTRL_FRAME_PONG:
            /* Never in several frames */
            return fin != 0;
        case WS_FRAME_TEXT:
        case WS_FRAME_BINARY:
            /*
                The message before didn't end : only control frames come
                between the frames of a message
            */
            return websocket->message_opcode == 0;
        case WS_FRAME_CONTINUATION:
            return websocket->message_opcode != 0;
        default:
            return 0;
    }
}

/* The frame is a text, or goes on with one */
static int ape_ws_is_text(websocket_state *websocket)
{
    int opcode = websocket->frame_payload.start & 0x0F;

    return opcode == WS_FRAME_TEXT
           || (opcode == WS_FRAME_CONTINUATION
               && websocket->message_opcode == WS_FRAME_TEXT);
}

/*
    The length of the payload is known : check it and go to the next step.
    Returns 0 if nothing more must be processed.
*/
static int ape_ws_length_done(websocket_state *websocket)
{
    if (websocket->frame_payload.extended_length > APE_WS_MAX_PAYLOAD_SIZE) {
        return ape_ws_refuse_frame(websocket, WS_CLOSE_TOO_BIG);
    }

    if ((websocket->frame_payload.start & 0x08)
        && websocket->frame_payload.extended_length > WS_CTRL_MAX_PAYLOAD) {
        return ape_ws_refuse_frame(websocket, WS_CLOSE_PROTOCOL_ERROR);
    }

    /* A message in several frames has the limit of one in a frame */
    if ((websocket->frame_payload.start & 0x0F) == WS_FRAME_CONTINUATION
        && websocket->frame_payload.extended_length
               > APE_WS_MAX_PAYLOAD_SIZE - websocket->message_len) {
        return ape_ws_refuse_frame(websocket, WS_CLOSE_TOO_BIG);
    }

    websocket->step = websocket->mask ? WS_STEP_KEY : WS_STEP_DATA;

    /* "no application data" (with a mask, checked once the key is read) */
    if (!websocket->mask && !websocket->frame_payload.extended_length) {
        if (!ape_ws_process_end_message(websocket)) {
            return 0;
        }

        websocket->frame_pos = -1;
    }

    return 1;
}

static int ape_ws_process_end_message(websocket_state *websocket)
{
    unsigned char opcode = websocket->frame_payload.start & 0x0F;
    int fin              = websocket->frame_payload.start & 0x80;
    int wrong;

    /* A text that ends in the middle of a character */
    if (fin && ape_ws_is_text(websocket) && websocket->utf8 != 0) {
        return ape_ws_refuse_frame(websocket, WS_CLOSE_INVALID_DATA);
    }

    switch (opcode) {
        case WS_CTRL_FRAME_CLOSE:
            wrong = ape_ws_check_close(websocket->data, websocket->data_inkey);
            if (wrong) {
                return ape_ws_refuse_frame(websocket, wrong);
            }
            if (websocket->close_sent) {
                /*
                    The answer to ours : both ends are done. A server lets
                    the client close first, as in ape_ws_close_with() : who
                    does has the TIME_WAIT.
                */
                if (websocket->is_client) {
                    APE_socket_shutdown(websocket->socket);
                }
            } else {
                /* Answered with the code it has, if any */
                ape_ws_close_with(websocket, websocket->data,
                                  websocket->data_inkey >= 2 ? 2 : 0);
            }
            ape_ws_reset_frame_state(websocket);
            /* Don't process anything more */
            websocket->step = WS_STEP_END;
            return 0;
        case WS_CTRL_FRAME_PING:
            /* The payload tells the other end which ping this answers */
            ape_ws_send_frame(websocket, WS_CTRL_FRAME_PONG, websocket->data,
                              websocket->data_inkey);
            break;
        case WS_CTRL_FRAME_PONG:
            break;
        case WS_FRAME_TEXT:
        case WS_FRAME_BINARY:
            if (fin) {
                websocket->on_frame(websocket,
                                    websocket->data ? websocket->data
                                                    : (const unsigned char *)"",
                                    websocket->data_inkey,
                                    opcode == WS_FRAME_BINARY);
            } else {
                /*
                    The first frame of a message (until 2026-12-20 it was
                    given alone, and its continuations dropped) : kept until
                    its last one
                */
                websocket->message        = websocket->data;
                websocket->message_len    = websocket->data_inkey;
                websocket->message_opcode = opcode;
                websocket->data           = NULL;
                websocket->data_size      = 0;
            }
            break;
        case WS_FRAME_CONTINUATION:
            if (!ape_ws_append_to_message(websocket)) {
                /* More than a message can have */
                return ape_ws_refuse_frame(websocket, WS_CLOSE_TOO_BIG);
            }

            if (fin) {
                ape_ws_deliver_message(websocket);
            }
            break;
        default:
            /* Not reached, see ape_ws_check_start() */
            break;
    }

    ape_ws_reset_frame_state(websocket);

    return 1;
}

void ape_ws_process_frame(websocket_state *websocket, const char *buf,
                          size_t len)
{
    unsigned char *pData;
    size_t pos;

    for (pData = (unsigned char *)buf, pos = 0; pos < len; pos++, pData++) {

        switch (websocket->step) {
            case WS_STEP_KEY:
                /* Copy the xor key (32 bits) */
                websocket->key.val[websocket->key.pos] = *pData;

                if (++websocket->key.pos == 4) {
                    websocket->step       = WS_STEP_DATA;
                    websocket->data_inkey = 0;

                    if (!websocket->frame_payload
                             .extended_length) { /* "no application data" */

                        if (!ape_ws_process_end_message(websocket)) {
                            return;
                        }

                        websocket->frame_pos = -1;
                    }
                }
                break;
            case WS_STEP_START:
                /* Contain fragmentation infos & opcode (+ reserved bits) */
                websocket->frame_payload.start = *pData;

                if (!ape_ws_check_start(websocket)) {
                    (void)ape_ws_refuse_frame(websocket, WS_CLOSE_PROTOCOL_ERROR);
                    return;
                }
                if (websocket->message_opcode == 0) {
                    websocket->utf8 = 0;
                }

                websocket->step                = WS_STEP_LENGTH;
                websocket->data_inkey          = 0;

                break;
            case WS_STEP_LENGTH:
                /* Check for MASK bit */
                websocket->mask = (*pData & 0x80);

                switch (*pData & 0x7F) { /* 7bit length */
                    case 126:
                        /* Following 16bit are length */
                        websocket->step = WS_STEP_SHORT_LENGTH;
                        break;
                    case 127:
                        /* Following 64bit are length */
                        websocket->step = WS_STEP_EXTENDED_LENGTH;
                        break;
                    default:
                        /* We have the actual length */
                        websocket->frame_payload.extended_length
                            = *pData & 0x7F;

                        if (!ape_ws_length_done(websocket)) {
                            return;
                        }

                        break;
                }
                break;
            case WS_STEP_SHORT_LENGTH:
                memcpy(((char *)&websocket->frame_payload)
                           + (websocket->frame_pos),
                       pData, 1);

                if (websocket->frame_pos == 3) {

                    websocket->frame_payload.extended_length
                        = ntohs(websocket->frame_payload.short_length);

                    if (!ape_ws_length_done(websocket)) {
                        return;
                    }
                }
                break;
            case WS_STEP_EXTENDED_LENGTH:
                memcpy(((char *)&websocket->frame_payload)
                           + (websocket->frame_pos),
                       pData, 1);

                if (websocket->frame_pos == 9) {

                    /* The 4 upper bytes of the length must be 0 */
                    if ((websocket->frame_payload.extended_length
                         & 0xFFFFFFFFULL) != 0) {
                        (void)ape_ws_refuse_frame(websocket, WS_CLOSE_TOO_BIG);
                        return;
                    }

                    websocket->frame_payload.extended_length
                        = ntohl(websocket->frame_payload.extended_length >> 32);

                    if (!ape_ws_length_done(websocket)) {
                        return;
                    }
                }
                break;
            case WS_STEP_DATA: {
                /* All that is there of the payload */
                size_t left = websocket->frame_payload.extended_length;
                size_t run  = ape_min(len - pos, left);
                size_t have = websocket->data_inkey;
                unsigned char *out;

                /*
                    Room for it and the final 0. The buffer grows as the
                    payload comes, up to the length announced : a peer that
                    announces 64 MB and sends one byte doesn't make us take
                    them
                */
                if (have + run + 1 > websocket->data_size) {
                    size_t size = ape_max(websocket->data_size * 2, 4096);
                    unsigned char *grown;

                    size  = ape_min(ape_max(size, have + run + 1), have + left + 1);
                    grown = (unsigned char *)realloc(websocket->data, size);

                    if (grown == NULL) {
                        (void)ape_ws_refuse_frame(websocket, WS_CLOSE_TOO_BIG);
                        return;
                    }

                    websocket->data      = grown;
                    websocket->data_size = size;
                }

                out = websocket->data + have;

                if (websocket->mask) {
                    /* From where the payload is in the key */
                    unsigned char key[4];
                    size_t i;

                    for (i = 0; i < 4; i++) {
                        key[i] = websocket->key.val[(have + i) % 4];
                    }
                    for (i = 0; i < run; i++) {
                        out[i] = pData[i] ^ key[i % 4];
                    }
                } else {
                    memcpy(out, pData, run);
                }

                if (ape_ws_is_text(websocket)
                    && !ape_ws_utf8(&websocket->utf8, out, run)) {
                    (void)ape_ws_refuse_frame(websocket, WS_CLOSE_INVALID_DATA);
                    return;
                }

                websocket->data_inkey += run;
                websocket->frame_payload.extended_length -= run;

                /* The loop counts the last one */
                pos += run - 1;
                pData += run - 1;

                if (websocket->frame_payload.extended_length == 0) {
                    websocket->data[websocket->data_inkey] = '\0';

                    if (!ape_ws_process_end_message(websocket)) {
                        return;
                    }

                    websocket->frame_pos = -1;
                }
                break;
            }
            default:
                break;
        }
        websocket->frame_pos++;
    }
}

