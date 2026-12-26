/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "ape_log.h"

#ifdef _WIN32
#include "ape_common.h"

static SRWLOCK g_lock = SRWLOCK_INIT;
#define LOG_LOCK() AcquireSRWLockExclusive(&g_lock)
#define LOG_UNLOCK() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_LOCK() pthread_mutex_lock(&g_lock)
#define LOG_UNLOCK() pthread_mutex_unlock(&g_lock)
#endif

/*
    One for the process, whatever the thread that logs (until 2026-12-26 it
    was the one of the loop of the thread : a thread without a loop crashed).
    The lock is held while the callback runs : once APE_setlogger() returned,
    nothing uses the logger there was before.
*/
static ape_logger_t g_logger;

void APE_setlogger(const ape_log_lvl_t lvl,
    const ape_log_init_callback_t init, const ape_log_log_callback_t log,
    const ape_log_cleanup_callback_t cleanup, void *ctx)
{
    ape_logger_t *logger = &g_logger;

    LOG_LOCK();

    if (logger->cleanup) {
        logger->cleanup(logger->ctx, logger->cb_args);
    }

    logger->lvl = lvl;
    logger->init = init;
    logger->log = log;
    logger->cleanup = cleanup;
    logger->ctx = ctx;
    logger->cb_args = init ? init(ctx) : NULL;

    LOG_UNLOCK();
}

const char *APE_getloglabel(ape_log_lvl_t lvl)
{
    return ape_log_levellabels[lvl];
}

int APE_log(const ape_log_lvl_t lvl,
    const char *tag, const char *buffer)
{
    ape_logger_t *logger = &g_logger;
    int logged           = 0;

    LOG_LOCK();

    if (logger->log && lvl <= logger->lvl) {
        logger->log(logger->ctx, logger->cb_args, lvl, tag, buffer);
        logged = 1;
    }

    LOG_UNLOCK();

    return logged;
}

int APE_logf(const ape_log_lvl_t lvl,
    const char *tag, const char * fmt, ...)
{
    int logged;
    va_list args;
    char *buff;

    LOG_LOCK();
    logged = g_logger.log && lvl <= g_logger.lvl;
    LOG_UNLOCK();

    /* Nothing is formatted for nobody */
    if (!logged) {
        return 0;
    }

    va_start(args, fmt);
    logged = vasprintf(&buff, fmt, args);
    va_end(args);

    if (logged == -1) {
        return 0;
    }

    logged = APE_log(lvl, tag, buff);

    free(buff);

    return logged;
}

