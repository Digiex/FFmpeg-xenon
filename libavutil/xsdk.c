/*
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "config.h"
#include "xsdk.h"

#if defined(__XSDK__)
#include <stdatomic.h>
#include <pthread.h>

#include "xsdk/thread.h"
#include "thread.h"

static atomic_uint hardware_threads;
static atomic_uint created;

void av_xsdk_set_hardware_threads(unsigned mask)
{
    atomic_store_explicit(&hardware_threads, mask & ((1u << XSDK_HARDWARE_THREADS) - 1),
                          memory_order_relaxed);
}

void avpriv_xsdk_place_thread(pthread_t thread)
{
    unsigned mask = atomic_load_explicit(&hardware_threads, memory_order_relaxed);
    unsigned next = atomic_fetch_add_explicit(&created, 1, memory_order_relaxed);
    unsigned target;
    if (!mask) {
        target = (xsdk_thread_hardware_thread() + 1 + next) % XSDK_HARDWARE_THREADS;
    } else {
        unsigned count = __builtin_popcount(mask), skip = next % count;
        for (target = 0; !(mask & (1u << target)) || skip--; target++)
            ;
    }
    xsdk_thread_place(xsdk_pthread_handle(thread), target);
}
#else
void av_xsdk_set_hardware_threads(unsigned mask)
{
}
#endif
