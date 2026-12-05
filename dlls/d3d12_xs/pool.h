/*
 * Scarlett placed resource pool search
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_D3D12_XS_POOL_H
#define __WINE_D3D12_XS_POOL_H

#include <stdint.h>

#define XS_POOL_LARGE_ALIGNMENT 65536u

enum xs_pool_fit_kind
{
    XS_POOL_FIT_ANY,
    XS_POOL_FIT_ALIGNED,
    XS_POOL_FIT_COUNT,
};

struct xs_pool_fit
{
    uint64_t bytes[XS_POOL_FIT_COUNT];
};

static inline struct xs_pool_fit xs_pool_range_fit(uint64_t offset, uint64_t size)
{
    uint64_t padding = -offset & (XS_POOL_LARGE_ALIGNMENT - 1u);

    return (struct xs_pool_fit){{size, padding < size ? size - padding : 0}};
}

static inline struct xs_pool_fit xs_pool_combine_fits(struct xs_pool_fit a, struct xs_pool_fit b)
{
    unsigned int kind;

    for (kind = 0; kind < XS_POOL_FIT_COUNT; ++kind)
        if (b.bytes[kind] > a.bytes[kind]) a.bytes[kind] = b.bytes[kind];
    return a;
}

/* The block slots are the leaves of a complete tree. Unused slots have
 * zero capacity. A parent holds the largest span of either child. */
static inline void xs_pool_set_fit(struct xs_pool_fit *fits, unsigned int leaves, unsigned int block,
        struct xs_pool_fit fit)
{
    unsigned int node = leaves + block;

    while (fits[node].bytes[XS_POOL_FIT_ANY] != fit.bytes[XS_POOL_FIT_ANY]
            || fits[node].bytes[XS_POOL_FIT_ALIGNED] != fit.bytes[XS_POOL_FIT_ALIGNED])
    {
        fits[node] = fit;
        if (node == 1) break;
        node /= 2;
        fit = xs_pool_combine_fits(fits[2 * node], fits[2 * node + 1]);
    }
}

/* Find the first possible block at or after start. The caller still
 * checks the exact range offsets for the requested alignment. */
static inline unsigned int xs_pool_find_fit(const struct xs_pool_fit *fits, unsigned int leaves,
        unsigned int start, uint64_t size, uint64_t alignment)
{
    enum xs_pool_fit_kind kind = alignment >= XS_POOL_LARGE_ALIGNMENT ? XS_POOL_FIT_ALIGNED : XS_POOL_FIT_ANY;
    unsigned int node = leaves + start;

    if (start >= leaves || fits[1].bytes[kind] < size) return leaves;
    if (fits[node].bytes[kind] >= size) return start;
    for (; node > 1; node /= 2)
    {
        if (node & 1 || fits[node + 1].bytes[kind] < size) continue;
        for (++node; node < leaves;)
        {
            node *= 2;
            if (fits[node].bytes[kind] < size) ++node;
        }
        return node - leaves;
    }
    return leaves;
}

#endif
