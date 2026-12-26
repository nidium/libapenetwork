/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <filesystem>
#include <string>
#include <thread>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "unittest.h"

#include <ape_netlib.h>
#include <ape_log.h>


static void loglog(void *ctx, void *cb_args, ape_log_lvl_t lvl, const char * tag,
    const char * buffer )
{
    FILE *file_h = (FILE *)cb_args;
    if (file_h) {
        int datelen;
        char date[32];
        time_t log_ts;

        log_ts = time(NULL);
        datelen = strftime(&date[0], 32, "%Y-%m-%d %H:%M:%S - ", localtime(&log_ts));
        fprintf(file_h, "%s\t%s\n", date, buffer);
    }
}

static void *loginit(void *ctx)
{
    std::string path      = (std::filesystem::temp_directory_path() / "test_ape_logging.log").string();
    const char * tmp_file = path.c_str();

    FILE *file_h = fopen(tmp_file, "wb");

    fprintf(file_h, "writing stuff\n");

    return file_h;
}

static void logcleanup (void *ctx, void * cb_args)
{
    FILE *file_h = (FILE *)cb_args;

    if (file_h) {
        fprintf(file_h, "clearing log\n");
        fflush(file_h);
        fclose(file_h);
    }
}

TEST(Logger,  Logger)
{
    ape_global *g_ape;
    g_ape = APE_init();
    int fwd;

    APE_setlogger(APE_LOG_ERROR, loginit, loglog, logcleanup, NULL);

    fwd = APE_logf(APE_LOG_ERROR, "tag", "should %s print", "indeed");
    EXPECT_TRUE(fwd == 1);
    fwd = APE_logf(APE_LOG_INFO, "tag", "should %s print", "not");
    EXPECT_TRUE(fwd == 0);
    fwd = APE_log(APE_LOG_ERROR, "tag", "should print");
    EXPECT_TRUE(fwd == 1);
    fwd = APE_log(APE_LOG_INFO, "tag", "should not print");
    EXPECT_TRUE(fwd == 0);

    // Runs the cleanup of the one above
    APE_setlogger(APE_LOG_ERROR, NULL, NULL, NULL, NULL);
    EXPECT_EQ(APE_log(APE_LOG_ERROR, "tag", "nobody listens"), 0);

    APE_destroy(g_ape);
}

static void thread_log(void *ctx, void *cb_args, ape_log_lvl_t lvl,
                       const char *tag, const char *buffer)
{
    static_cast<std::string *>(ctx)->append(buffer);
}

// A thread that has no loop logs as the others do
TEST(Logger, FromAnotherThread)
{
    ape_global *ape = APE_init();
    std::string lines;
    int logged = 0;

    APE_setlogger(APE_LOG_ERROR, NULL, thread_log, NULL, &lines);

    std::thread thread([&] {
        logged = APE_logf(APE_LOG_ERROR, "tag", "from %s", "a thread");
    });
    thread.join();

    APE_setlogger(APE_LOG_ERROR, NULL, NULL, NULL, NULL);
    APE_destroy(ape);

    EXPECT_EQ(logged, 1);
    EXPECT_EQ(lines, "from a thread");
}

