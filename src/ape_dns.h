/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_DNS_H_
#define __APE_DNS_H_

#define _HAS_DNS_SUPPORT

#include "ape_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
    The status given to the callback : APE_DNS_SUCCESS, or the error of the
    resolver (of c-ares on Linux, of dns_sd on Apple's systems, of Winsock on
    Windows).
*/
#define APE_DNS_SUCCESS 0

typedef int (*ape_gethostbyname_callback)(const char *ip, void *arg,
                                          int status);

typedef struct _ape_dns_cb_argv {
    ape_global *ape;
    ape_gethostbyname_callback callback;
    const char *origin;
    void *arg;
    int invalidate : 4;
    int done : 4;
    /* Apple, Windows : the query, and the list of the pending ones */
    void *query;
    struct _ape_dns_cb_argv *prev;
    struct _ape_dns_cb_argv *next;
} ape_dns_state;

/* The callback of the query won't be called */
void ape_dns_invalidate(ape_dns_state *state);
int ape_dns_init(ape_global *ape);
void ape_dns_destroy(ape_global *ape);
#ifdef _WIN32
/* The loop was woken up : calls back for the queries that were answered */
void ape_dns_answers(ape_global *ape);
#endif

/*
    The IPv4 address of a name. The callback can be called before it returns
    (an address, an error) : NULL is returned then.
*/
ape_dns_state *ape_gethostbyname(const char *host,
                                 ape_gethostbyname_callback callback, void *arg,
                                 ape_global *ape);

#ifdef __cplusplus
}
#endif

#endif
