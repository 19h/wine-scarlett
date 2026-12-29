/*
 * Scarlett pipeline worker queues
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

#ifndef __WINE_XS_PSO_QUEUE_H
#define __WINE_XS_PSO_QUEUE_H

#include <stddef.h>

struct xs_pso;

/* Protected by precompile_lock. The first requested entries are needed by
 * command recording. Queue growth preserves this count and both FIFO orders. */
struct xs_precompile_ring
{
    struct xs_pso **items;
    unsigned int head, tail, cap, requested;
};

/* Move an existing entry to the back of the requested prefix, retaining
 * its reference, worker class and original completion accounting. */
static inline void xs_precompile_promote_slot(struct xs_precompile_ring *ring, unsigned int pos)
{
    struct xs_pso *pso = ring->items[pos];
    unsigned int mask = ring->cap - 1;
    unsigned int dst = (ring->head + ring->requested) & mask;

    for (; pos != dst; pos = (pos - 1) & mask)
        ring->items[pos] = ring->items[(pos - 1) & mask];
    ring->items[dst] = pso;
    ++ring->requested;
}

static inline void xs_precompile_promote(struct xs_precompile_ring *ring, const struct xs_pso *pso)
{
    unsigned int mask = ring->cap - 1;
    unsigned int pos = (ring->head + ring->requested) & mask;

    for (; pos != ring->tail; pos = (pos + 1) & mask)
        if (ring->items[pos] == pso)
            xs_precompile_promote_slot(ring, pos);
}

/* Pair exclusion can leave older jobs at the front. Remove only the
 * selected entry, preserving their order even across a ring wrap. */
static inline struct xs_pso *xs_precompile_take(struct xs_precompile_ring *ring, unsigned int pos)
{
    struct xs_pso *pso = ring->items[pos];
    unsigned int mask = ring->cap - 1;

    if (((pos - ring->head) & mask) < ring->requested) --ring->requested;
    for (; pos != ring->head; pos = (pos - 1) & mask)
        ring->items[pos] = ring->items[(pos - 1) & mask];
    ring->items[ring->head] = NULL;
    ring->head = (ring->head + 1) & mask;
    return pso;
}

#endif
