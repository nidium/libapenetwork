/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_EVENTS_LOOP_H_
#define __APE_EVENTS_LOOP_H_

#include "ape_common.h"

#ifdef __cplusplus
extern "C" {
#endif


void APE_loop_run(ape_global *ape);
void APE_loop_stop();

typedef void (*ape_wakeup_callback_t)(ape_global *ape, void *arg);

/*
    Ask the loop to call the wake up callback, as soon as possible if it's
    waiting for events. This is the only function of the loop that can be
    called from any thread.
    The callback is called once on the thread of the loop, whatever the
    number of calls made before it runs.
*/
void APE_loop_wakeup(ape_global *ape);
void APE_loop_set_wakeup_callback(ape_global *ape,
                                  ape_wakeup_callback_t callback, void *arg);

#ifdef __cplusplus
}
#endif

#endif

