/*
 * Exercise the in-memory XS precompile queue without a driver cache.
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

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pso_queue.h"

struct xs_pso
{
    unsigned int id;
};

struct entry
{
    struct xs_pso *pso;
    unsigned int requested;
};

static unsigned int seed = 0x7d3120ab;

static unsigned int sample(unsigned int bound)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % bound;
}

static void test_ring(unsigned int initial_cap, unsigned int head)
{
    struct xs_pso psos[31], *storage[256] = {0}, *pso;
    struct xs_precompile_ring ring = {storage, head, head, initial_cap, 0};
    struct entry fifo[256];
    unsigned int count = 0, priority = 0, i, j, k, step, op, mask, requested, next;
    struct entry entry;

    for (i = 0; i < 31; ++i) psos[i].id = i;
    for (step = 0; step < 10000; ++step)
    {
        mask = ring.cap - 1;
        op = sample(10);
        if (count == mask && ring.cap < 256)
        {
            struct xs_pso *linear[256] = {0};

            for (i = 0; i < count; ++i) linear[i] = storage[(head + i) & mask];
            memcpy(storage, linear, sizeof(storage));
            ring.cap *= 2;
            mask = ring.cap - 1;
            ring.head = head = 0;
            ring.tail = count;
        }
        if (!count || (op < 5 && count < mask))
        {
            /* Includes deferral after the original worker has already
             * removed the pipeline, and multiple entries for one object. */
            pso = &psos[sample(31)];
            requested = sample(2);
            next = (ring.tail + 1) & mask;
            storage[ring.tail] = pso;
            if (requested) xs_precompile_promote_slot(&ring, ring.tail);
            ring.tail = next;
            j = requested ? priority++ : count;
            memmove(&fifo[j + 1], &fifo[j], (count - j) * sizeof(*fifo));
            fifo[j] = (struct entry){pso, requested};
            ++count;
        }
        else if (op < 7)
        {
            pso = &psos[sample(31)];
            xs_precompile_promote(&ring, pso);
            xs_precompile_promote(&ring, pso);
            for (i = priority; i < count; ++i)
            {
                if (fifo[i].pso != pso) continue;
                entry = fifo[i];
                entry.requested = 1;
                for (j = i; j > priority; --j) fifo[j] = fifo[j - 1];
                fifo[priority++] = entry;
            }
        }
        else
        {
            /* A busy mesh pair may leave an older job in the ring. */
            k = sample(count);
            pso = xs_precompile_take(&ring, (head + k) & mask);
            assert(pso == fifo[k].pso && !storage[head]);
            priority -= fifo[k].requested;
            --count;
            memmove(&fifo[k], &fifo[k + 1], (count - k) * sizeof(*fifo));
            head = (head + 1) & mask;
        }
        assert(head == ring.head && ring.tail == ((head + count) & mask));
        assert(priority == ring.requested);
        for (i = 0; i < count; ++i)
        {
            assert(fifo[i].requested == (i < priority));
            assert(storage[(head + i) & mask] == fifo[i].pso);
        }
    }
}

int main(void)
{
    struct xs_precompile_ring empty = {0};
    struct xs_pso unused = {0};
    unsigned int cap, start;

    xs_precompile_promote(&empty, &unused);
    assert(!empty.requested);
    for (cap = 2; cap <= 64; cap *= 2)
        for (start = 0; start < cap; ++start) test_ring(cap, start);
    puts("XS precompile ring order and priority passed");
    return 0;
}
