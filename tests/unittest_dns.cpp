/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_netlib.h>
#include <ape_dns.h>
#include <ape_events_loop.h>

static int shutdown_loop_on_resolve(const char *ip, void *arg, int status)
{
    EXPECT_EQ(status, APE_DNS_SUCCESS);
    EXPECT_STREQ(ip, (char *)arg);

    ape_running = 0;

    return 1;
}

TEST(DNS, Init)
{
    ape_global *g_ape;

    g_ape = APE_init();
    EXPECT_TRUE(g_ape->dns != NULL);

    APE_destroy(g_ape);
    EXPECT_TRUE(g_ape->dns == NULL);
}

static int never_called(const char *ip, void *arg, int status)
{
    ADD_FAILURE() << "the callback of an invalidated query was called";

    return 0;
}

static int stop_loop(void *arg)
{
    ape_running = 0;

    return 0;
}

TEST(DNS, Invalidate)
{
    ape_global *g_ape;
    ape_dns_state *dns_state;

    g_ape = APE_init();

    ape_running = g_ape->is_running = 1;
    // .invalid names never exist (RFC 6761)
    dns_state = ape_gethostbyname("nidium.invalid", never_called, NULL, g_ape);
    ASSERT_TRUE(dns_state != NULL);
    ape_dns_invalidate(dns_state);

    APE_timer_create(g_ape, 500, stop_loop, NULL);
    APE_loop_run(g_ape);

    APE_destroy(g_ape);
}

static int not_found(const char *ip, void *arg, int status)
{
    EXPECT_NE(status, APE_DNS_SUCCESS);
    EXPECT_TRUE(ip == NULL);
    *(int *)arg = 1;

    ape_running = 0;

    return 0;
}

TEST(DNS, NotFound)
{
    ape_global *g_ape;
    int called = 0;

    g_ape = APE_init();

    ape_running = g_ape->is_running = 1;
    ape_gethostbyname("nidium.invalid", not_found, &called, g_ape);
    if (!called) {
        APE_loop_run(g_ape);
    }
    EXPECT_EQ(called, 1);

    APE_destroy(g_ape);
}

TEST(DNS, Resolve)
{
    ape_global *g_ape;
    ape_dns_state *dns_state;

    g_ape = APE_init();

    ape_running = g_ape->is_running = 1;
    // A name that doesn't depend on the network : it's in the hosts file
    dns_state = ape_gethostbyname("localhost", shutdown_loop_on_resolve,
                                  (void *)"127.0.0.1", g_ape);
    APE_loop_run(g_ape);

    ape_running = g_ape->is_running = 1;
    dns_state = ape_gethostbyname("212.83.162.183", shutdown_loop_on_resolve,
                                  (void *)"212.83.162.183", g_ape);
    APE_loop_run(g_ape);

    APE_destroy(g_ape);
}

