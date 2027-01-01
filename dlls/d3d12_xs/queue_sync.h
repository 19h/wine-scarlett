/*
 * Scarlett cross-queue dependencies
 *
 * Copyright 2026 Wine GameOS contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_XS_QUEUE_SYNC_H
#define __WINE_XS_QUEUE_SYNC_H

#include <stdbool.h>
#include <stdint.h>

/* One per physical host queue, serialized by submit_lock. Only waited
 * refers to the other queue's fence. */
struct xs_queue_sync
{
    uint64_t submitted, upload, labels;
    uint64_t waited;
};

/* A consumer may reuse a previous wait only on the same producer fence.
 * A full upload also has to follow readers already executing on the peer. */
static inline uint64_t xs_queue_sync_wait(const struct xs_queue_sync *queue,
        const struct xs_queue_sync *peer, bool upload, bool order_upload, bool wait_labels)
{
    uint64_t value = upload ? (order_upload ? peer->submitted : 0) : peer->upload;

    if (wait_labels && peer->labels > value) value = peer->labels;
    return value > queue->waited ? value : 0;
}

static inline void xs_queue_sync_submit(struct xs_queue_sync *queue, uint64_t wait,
        bool upload, bool labels)
{
    if (wait) queue->waited = wait;
    ++queue->submitted;
    if (upload) queue->upload = queue->submitted;
    if (labels) queue->labels = queue->submitted;
}

#endif
