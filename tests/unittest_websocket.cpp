/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

#include "unittest.h"

#include <ape_websocket.h>

TEST(Websocket, Simple)
{
    websocket_state wss;

    ape_ws_init(&wss, 0);
    EXPECT_EQ(wss.step, WS_STEP_START);
    ape_ws_close(&wss);
}

static int ws_frames      = 0;
static size_t ws_last_len = 0;
/* What each call was given, and whether it was binary */
static std::vector<std::pair<std::string, int>> ws_messages;

static void ws_on_frame(websocket_state *state, const unsigned char *data,
                        ssize_t len, int binary)
{
    ws_frames++;
    ws_last_len = len;
    ws_messages.emplace_back(
        std::string(data ? reinterpret_cast<const char *>(data) : "",
                    data ? len : 0),
        binary);
}

static void ws_start(websocket_state *wss)
{
    ape_ws_init(wss, 0);
    wss->on_frame = ws_on_frame;
    ws_frames     = 0;
    ws_messages.clear();
}

TEST(Websocket, Frame)
{
    websocket_state wss;
    const char frame[] = { '\x81', 5, 'h', 'e', 'l', 'l', 'o' };

    ape_ws_init(&wss, 0);
    wss.on_frame = ws_on_frame;
    ws_frames    = 0;

    ape_ws_process_frame(&wss, frame, sizeof(frame));

    EXPECT_EQ(ws_frames, 1);
    EXPECT_EQ(ws_last_len, 5u);
    EXPECT_EQ(wss.step, WS_STEP_START);
}

TEST(Websocket, Frame64BitsLength)
{
    websocket_state wss;
    /* 300 bytes, with the length on 64 bits */
    char frame[10 + 300] = { '\x82', 127, 0, 0, 0, 0, 0, 0, 1, 44 };

    ape_ws_init(&wss, 0);
    wss.on_frame = ws_on_frame;
    ws_frames    = 0;

    ape_ws_process_frame(&wss, frame, sizeof(frame));

    EXPECT_EQ(ws_frames, 1);
    EXPECT_EQ(ws_last_len, 300u);
}

TEST(Websocket, FrameTooBig)
{
    websocket_state wss;
    /* The length is chosen by the other end : 4GB - 1, then 2^40 */
    const char frame[] = { '\x82', 127, 0, 0, 0, 0, '\xff', '\xff', '\xff', '\xff', 'a', 'b' };
    const char frame2[] = { '\x82', 127, 0, 0, 1, 0, 0, 0, 0, 0, 'a', 'b' };

    ape_ws_init(&wss, 0);
    wss.on_frame = ws_on_frame;
    ws_frames    = 0;

    ape_ws_process_frame(&wss, frame, sizeof(frame));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_END);
    EXPECT_TRUE(wss.data == NULL);

    /* What follows is ignored */
    ape_ws_process_frame(&wss, frame, sizeof(frame));
    EXPECT_EQ(ws_frames, 0);

    ape_ws_init(&wss, 0);
    wss.on_frame = ws_on_frame;

    ape_ws_process_frame(&wss, frame2, sizeof(frame2));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_END);
}

/*
    A message in several frames (what a browser sends for a long one) is given
    whole, once. It was dropped until December 2026 : its first frame was given
    alone and the others refused as unknown.
*/
TEST(Websocket, MessageInSeveralFrames)
{
    websocket_state wss;
    const char frames[] = {
        '\x01', 3, 'h', 'e', 'l', /* text, and more to come */
        '\x00', 2, 'l', 'o',      /* a continuation */
        '\x89', 0,                /* a ping : control frames come between */
        '\x80', 1, '!',           /* the last one */
        '\x81', 2, 'o', 'k'       /* then a message in one frame */
    };

    /* Given at once, then a byte at a time */
    for (size_t step : { sizeof(frames), static_cast<size_t>(1) }) {
        ws_start(&wss);

        for (size_t pos = 0; pos < sizeof(frames); pos += step) {
            ape_ws_process_frame(&wss, frames + pos, step);
        }

        ASSERT_EQ(ws_frames, 2) << step;
        EXPECT_EQ(ws_messages[0].first, "hello!");
        EXPECT_EQ(ws_messages[0].second, 0);
        EXPECT_EQ(ws_messages[1].first, "ok");
        EXPECT_EQ(wss.step, WS_STEP_START);
        EXPECT_TRUE(wss.message == NULL);
        EXPECT_EQ(wss.message_opcode, 0);

        ape_ws_release(&wss);
    }
}

/* As a client sends them : masked, each frame with its key */
TEST(Websocket, MaskedMessageInSeveralFrames)
{
    websocket_state wss;
    const unsigned char frames[] = {
        0x02, 0x82, 1, 2, 3, 4, 'a' ^ 1, 'b' ^ 2,
        0x00, 0x80, 5, 5, 5, 5, /* a frame of the message without data */
        0x80, 0x83, 9, 8, 7, 6, 'c' ^ 9, 'd' ^ 8, 'e' ^ 7
    };

    ws_start(&wss);
    ape_ws_process_frame(&wss, reinterpret_cast<const char *>(frames),
                        sizeof(frames));

    ASSERT_EQ(ws_frames, 1);
    EXPECT_EQ(ws_messages[0].first, "abcde");
    EXPECT_EQ(ws_messages[0].second, 1);

    ape_ws_release(&wss);
}

TEST(Websocket, FramesOutOfOrder)
{
    websocket_state wss;
    /* A continuation of nothing */
    const char alone[] = { '\x80', 1, 'a', '\x81', 1, 'b' };
    /* A message that starts while the one before didn't end */
    const char twice[] = { '\x01', 1, 'a', '\x01', 1, 'b', '\x80', 1, 'c' };

    ws_start(&wss);
    ape_ws_process_frame(&wss, alone, sizeof(alone));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_END);

    ws_start(&wss);
    ape_ws_process_frame(&wss, twice, sizeof(twice));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_END);
    EXPECT_TRUE(wss.message == NULL);
    EXPECT_TRUE(wss.data == NULL);
}

/* Frames that are accepted alone, and make more than a message can have */
TEST(Websocket, MessageTooBig)
{
    websocket_state wss;
    const unsigned int max = APE_WS_MAX_PAYLOAD_SIZE;
    const char first[] = { '\x02', 127, 0, 0, 0, 0,
                           static_cast<char>(max >> 24),
                           static_cast<char>(max >> 16),
                           static_cast<char>(max >> 8),
                           static_cast<char>(max) };
    const char second[] = { '\x80', 1, 'a' };
    std::vector<char> payload(1024 * 1024);

    ws_start(&wss);
    ape_ws_process_frame(&wss, first, sizeof(first));

    for (unsigned int sent = 0; sent < max; sent += payload.size()) {
        ape_ws_process_frame(&wss, payload.data(), payload.size());
    }

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_START);
    EXPECT_EQ(wss.message_len, max);

    /* Refused when its length is known */
    ape_ws_process_frame(&wss, second, 2);

    EXPECT_EQ(ws_frames, 0);
    EXPECT_EQ(wss.step, WS_STEP_END);
    EXPECT_TRUE(wss.message == NULL);
    EXPECT_EQ(wss.message_len, 0u);
}

/* What a connection that goes left of a frame and of a message */
TEST(Websocket, Release)
{
    websocket_state wss;
    const char frames[] = { '\x01', 3, 'h', 'e', 'l', '\x00', 4, 'l', 'o' };

    ws_start(&wss);
    ape_ws_process_frame(&wss, frames, sizeof(frames));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_TRUE(wss.message != NULL);
    EXPECT_TRUE(wss.data != NULL);

    ape_ws_release(&wss);

    EXPECT_TRUE(wss.message == NULL);
    EXPECT_TRUE(wss.data == NULL);
    EXPECT_EQ(wss.message_opcode, 0);

    /* Twice is once */
    ape_ws_release(&wss);
}

/*
//@TODO: ape_ws_write
//@TODO: void ape_ws_ping(websocket_state *state)
*/


// The example of RFC 6455
TEST(Websocket, ComputeKey)
{
    const char *key = "dGhlIHNhbXBsZSBub25jZQ==";
    char *accept = ape_ws_compute_key(key, strlen(key));

    ASSERT_TRUE(accept != NULL);
    EXPECT_STREQ(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    free(accept);

    // Keys are 24 characters : a longer one is refused
    EXPECT_TRUE(ape_ws_compute_key("0123456789012345678901234567890123", 34) == NULL);
}

/*
    A frame that announces a big payload costs what came of it : until
    2026-12-20 the whole payload was allocated at its first byte, so a peer
    that announced 64 MB, sent a byte and left made us take them.
*/
TEST(Websocket, BigFrameCostsWhatCame)
{
    websocket_state wss;
    const unsigned int max = APE_WS_MAX_PAYLOAD_SIZE;
    const char head[]      = { '\x82', 127, 0, 0, 0, 0,
                               static_cast<char>(max >> 24),
                               static_cast<char>(max >> 16),
                               static_cast<char>(max >> 8),
                               static_cast<char>(max), 'x' };
    std::vector<char> payload(100000, 'y');

    ws_start(&wss);
    ape_ws_process_frame(&wss, head, sizeof(head));

    EXPECT_EQ(ws_frames, 0);
    EXPECT_LE(wss.data_size, 4096u);

    /* It grows with the data, and the frame is whole once it all came */
    ape_ws_process_frame(&wss, payload.data(), payload.size());

    EXPECT_GE(wss.data_size, 100001u);
    EXPECT_LE(wss.data_size, 4u * 100001u);

    ape_ws_release(&wss);

    EXPECT_TRUE(wss.data == NULL);
    EXPECT_EQ(wss.data_size, 0u);
}

#ifndef _WIN32
#include <ape_netlib.h>
#include <sys/socket.h>
#include <unistd.h>

// A state whose socket is one end of a pair : what it sends is read from the other
struct ws_pair {
    ape_global *ape;
    websocket_state wss;
    int fds[2];

    explicit ws_pair(int isclient) : ape(APE_init())
    {
        EXPECT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        ape_ws_init(&wss, isclient);
        wss.on_frame             = ws_on_frame;
        wss.socket               = APE_socket_new(APE_SOCKET_PT_UNIX, fds[0], ape);
        wss.socket->states.state = APE_SOCKET_ST_ONLINE;
        wss.socket->states.type  = APE_SOCKET_TP_CLIENT;
    }

    ~ws_pair()
    {
        ape_ws_release(&wss);
        ape_socket_destroy(wss.socket);
        close(fds[1]);
        APE_destroy(ape);
    }

    void receive(const std::string &data)
    {
        ape_ws_process_frame(&wss, data.data(), data.size());
    }

    std::string sent()
    {
        char data[512];
        ssize_t len = recv(fds[1], data, sizeof(data), MSG_DONTWAIT);

        return std::string(data, len > 0 ? len : 0);
    }
};

// The answer has what the ping had (RFC 6455, 5.5.3)
TEST(Websocket, PongHasThePayloadOfThePing)
{
    {
        ws_pair server(0);

        server.receive(std::string("\x89\x02hi", 4));
        EXPECT_EQ(server.sent(), std::string("\x8a\x02hi", 4));

        server.receive(std::string("\x89\x00", 2));
        EXPECT_EQ(server.sent(), std::string("\x8a\x00", 2));
    }

    // Masked by a client
    ws_pair client(1);
    client.receive(std::string("\x89\x02hi", 4));
    std::string pong = client.sent();

    ASSERT_EQ(pong.size(), 8u);
    EXPECT_EQ(pong.substr(0, 2), "\x8a\x82");
    EXPECT_EQ(pong[6] ^ pong[2], 'h');
    EXPECT_EQ(pong[7] ^ pong[3], 'i');
}

TEST(Websocket, Close)
{
    // Answered with its code, and nothing is read after it
    {
        ws_pair closed(0);

        ws_frames = 0;
        closed.receive(std::string("\x88\x04\x03\xe8ok\x81\x01x", 9));
        EXPECT_EQ(closed.sent(), std::string("\x88\x02\x03\xe8", 4));
        EXPECT_EQ(ws_frames, 0);
        EXPECT_EQ(closed.wss.step, WS_STEP_END);
        EXPECT_EQ(closed.wss.socket->states.state, APE_SOCKET_ST_ONLINE);
    }

    // The answer to ours : the client closes at once, the server lets it do it first (TIME_WAIT)
    for (int isclient = 0; isclient < 2; isclient++) {
        ws_pair closing(isclient);

        ape_ws_close(&closing.wss);
        EXPECT_EQ(closing.sent().substr(0, 1), "\x88");
        closing.receive(std::string("\x88\x00", 2));
        EXPECT_EQ(closing.wss.socket->states.state,
                  isclient ? APE_SOCKET_ST_SHUTDOWN : APE_SOCKET_ST_ONLINE);
        EXPECT_TRUE(closing.wss.socket->delay_timer != NULL);
    }
}
#endif

// Asked before the connection is made
TEST(Websocket, NoSocketYet)
{
    websocket_state wss;

    ape_ws_init(&wss, 1);
    ape_ws_ping(&wss);
    ape_ws_close(&wss);
    EXPECT_EQ(wss.close_sent, 0);
}

static std::string ws_payload;

static void ws_keep(websocket_state *state, const unsigned char *data, ssize_t len, int binary)
{
    ws_payload.assign((const char *)data, len);
}

// The payload is copied by runs : wherever the pieces are cut, with a mask or not
TEST(Websocket, CutAnywhere)
{
    std::string payload;

    for (int i = 0; i < 300; i++) {
        payload += (char)(i * 7);
    }

    for (int masked = 0; masked < 2; masked++) {
        const char key[4] = { 0x11, 0x22, 0x33, 0x44 };
        std::string frame("\x82\x7e\x01\x2c", 4);

        if (masked) {
            frame[1] = (char)0xfe;
            frame.append(key, 4);
        }
        for (size_t i = 0; i < payload.size(); i++) {
            frame += masked ? (char)(payload[i] ^ key[i % 4]) : payload[i];
        }
        // Another one, right behind
        frame += frame;

        for (size_t piece = 1; piece <= frame.size(); piece++) {
            websocket_state wss;

            ape_ws_init(&wss, !masked);
            wss.on_frame = ws_keep;
            ws_payload.clear();

            for (size_t pos = 0; pos < frame.size(); pos += piece) {
                std::string part = frame.substr(pos, piece);
                ape_ws_process_frame(&wss, part.data(), part.size());
            }

            ASSERT_EQ(ws_payload, payload) << "masked " << masked << " by " << piece;
            ape_ws_release(&wss);
        }
    }
}

#ifndef _WIN32
// What the server answers to |data|, given whole, then byte by byte
static std::string ws_answer(const std::string &data)
{
    std::string whole, bytes;

    {
        ws_pair server(0);
        server.receive(data);
        whole = server.sent();
    }
    {
        ws_pair server(0);
        for (char c : data) {
            server.receive(std::string(1, c));
        }
        bytes = server.sent();
    }
    EXPECT_EQ(whole, bytes);

    return whole;
}

static std::string ws_closed(int code)
{
    return std::string("\x88\x02", 2) + (char)(code >> 8) + (char)(code & 0xFF);
}

static std::string ws_text(const std::string &text, char start = '\x81')
{
    return std::string(1, start) + (char)text.size() + text;
}

TEST(Websocket, RefusedFrames)
{
    // Reserved bits, opcodes that don't exist, control frames in parts
    for (int start : { 0xC1, 0xA1, 0x91, 0x83, 0x87, 0x8B, 0x8F, 0x09, 0x0A, 0x08 }) {
        EXPECT_EQ(ws_answer(std::string(1, (char)start) + '\x01' + 'x'), ws_closed(1002)) << start;
    }
    // Nothing to continue, and a message in another one
    EXPECT_EQ(ws_answer(ws_text("x", '\x80')), ws_closed(1002));
    EXPECT_EQ(ws_answer(ws_text("x", '\x01') + ws_text("y")), ws_closed(1002));
    // A control frame too long
    EXPECT_EQ(ws_answer(std::string("\x89\x7e\x00\x7e", 4)), ws_closed(1002));
}

TEST(Websocket, Utf8)
{
    // The limits of each length
    for (const char *text : { "", "abcdefghijklmnop", "\x7f", "\xc2\x80", "\xdf\xbf", "\xe0\xa0\x80",
                              "\xed\x9f\xbf", "\xee\x80\x80", "\xef\xbf\xbf", "\xf0\x90\x80\x80",
                              "\xf4\x8f\xbf\xbf", "abcdefgh\xce\xba" }) {
        EXPECT_EQ(ws_answer(ws_text(text)), "") << text;
        // Cut in two messages, with a ping between them
        for (size_t cut = 0; cut <= strlen(text); cut++) {
            EXPECT_EQ(ws_answer(ws_text(std::string(text, cut), '\x01') + std::string("\x89\x00", 2)
                                + ws_text(text + cut, '\x80')),
                      std::string("\x8a\x00", 2));
        }
    }

    // Too long for what they say, surrogates, after the last one, alone, not ended
    for (const char *text : { "\x80", "\xc0\x80", "\xc1\xbf", "\xe0\x9f\xbf", "\xed\xa0\x80", "\xf0\x8f\xbf\xbf",
                              "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xff", "\xce", "\xe2\x82", "\xf0\x9f\x98",
                              "abcdefgh\xce", "\xce" "a" }) {
        EXPECT_EQ(ws_answer(ws_text(text)), ws_closed(1007)) << text;
        // Bytes are bytes
        EXPECT_EQ(ws_answer(ws_text(text, '\x82')), "") << text;
    }
}

TEST(Websocket, CloseCodes)
{
    auto close = [](int code, const std::string &reason) {
        return ws_text(std::string() + (char)(code >> 8) + (char)(code & 0xFF) + reason, '\x88');
    };

    for (int code : { 1000, 1003, 1007, 1014, 3000, 4999 }) {
        EXPECT_EQ(ws_answer(close(code, "why")), ws_closed(code)) << code;
    }
    for (int code : { 0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000, 65535 }) {
        EXPECT_EQ(ws_answer(close(code, "why")), ws_closed(1002)) << code;
    }
    EXPECT_EQ(ws_answer(ws_text("x", '\x88')), ws_closed(1002));
    EXPECT_EQ(ws_answer(close(1000, "\xce")), ws_closed(1007));
}
#endif
