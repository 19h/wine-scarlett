/* CPU-only test of the placed-resource pool's free-span index.
 * cc -O2 -Wall -o xs-pool-index-parity tools/xs-replay/xs-pool-index-parity.c
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../dlls/d3d12_xs/pool.h"

enum { CAPACITY = 256, BLOCKS = 224, RANGES = 29, PASSES = 65536, KIB = 1024 };

struct range
{
    uint64_t start, size;
};

struct block
{
    struct range ranges[RANGES + 1];
    unsigned int count;
    uint64_t free_bytes;
};

static struct xs_pool_fit block_fit(const struct block *block)
{
    struct xs_pool_fit fit = {0};
    unsigned int i;

    for (i = 0; i < block->count; ++i)
        fit = xs_pool_combine_fits(fit, xs_pool_range_fit(block->ranges[i].start, block->ranges[i].size));
    return fit;
}

static unsigned int find(const struct block *blocks, const struct xs_pool_fit *fits, unsigned int count,
        unsigned int capacity, unsigned int start, uint64_t size, uint64_t alignment, uint64_t *offset)
{
    unsigned int b, i;

    for (b = start; b < count; ++b)
    {
        if (fits && (b = xs_pool_find_fit(fits, capacity, b, size, alignment)) >= count) break;
        if (blocks[b].free_bytes < size) continue;
        for (i = 0; i < blocks[b].count; ++i)
        {
            const struct range *range = &blocks[b].ranges[i];
            uint64_t at = (range->start + alignment - 1) & ~(alignment - 1);

            if (at + size <= range->start + range->size)
            {
                *offset = at;
                return b;
            }
        }
    }
    return count;
}

static void check_search(void)
{
    static const unsigned int alignments[] = {256, 4096, 65536, 4194304};
    static const unsigned int sizes[] = {1, 4096, 16384, 65536, 262144, 1048576};
    struct xs_pool_fit fits[2 * CAPACITY] = {0};
    struct block blocks[CAPACITY] = {0};
    unsigned int i, a, n, capacity;

    for (capacity = 16; capacity <= CAPACITY; capacity *= 2)
    {
        memset(fits, 0, sizeof(fits));
        for (i = 0; i < capacity; ++i)
        {
            struct block *block = &blocks[i];

            block->count = i % 4 ? 1 : 0;
            block->ranges[0] = (struct range){(i * 13 % 1025) * 4096u, i % 19 * 4096u};
            block->free_bytes = block->count ? block->ranges[0].size : 0;
            xs_pool_set_fit(fits, capacity, i, block_fit(block));
        }
        assert(xs_pool_find_fit(fits, capacity, capacity, 1, 256) == capacity);
        xs_pool_set_fit(fits, capacity, capacity - 1, (struct xs_pool_fit){0});
        memset(&blocks[capacity - 1], 0, sizeof(blocks[0]));
        for (a = 0; a < sizeof(alignments) / sizeof(*alignments); ++a)
            for (n = 0; n < sizeof(sizes) / sizeof(*sizes); ++n)
                for (i = 0; i < capacity; ++i)
                {
                    uint64_t indexed_offset = 0, scanned_offset = 0;
                    unsigned int indexed = find(blocks, fits, capacity, capacity, i, sizes[n],
                            alignments[a], &indexed_offset);
                    unsigned int scanned = find(blocks, NULL, capacity, capacity, i, sizes[n],
                            alignments[a], &scanned_offset);

                    assert(indexed == scanned && indexed_offset == scanned_offset);
                }
    }
}

int main(int argc, char **argv)
{
    struct xs_pool_fit fits[2 * CAPACITY] = {0};
    struct block blocks[CAPACITY] = {0};
    const uint64_t alignment = XS_POOL_LARGE_ALIGNMENT;
    const uint64_t size = 64 * KIB;
    unsigned int block_count, ranges, b, p, i;
    struct timespec begin, end;
    uint64_t checksum = 0;
    int indexed;

    if (argc != 3 || (strcmp(argv[1], "base") && strcmp(argv[1], "index"))) return 1;
    indexed = !strcmp(argv[1], "index");
    block_count = strtoul(argv[2], NULL, 10);
    if (!block_count) block_count = !strcmp(argv[2], "small") ? 4 : BLOCKS;
    if (block_count > CAPACITY) return 1;
    ranges = !strcmp(argv[2], "fragmented") ? RANGES : 0;
    check_search();
    for (b = 0; b < block_count; ++b)
    {
        struct block *block = &blocks[b];

        for (i = 0; i < ranges; ++i)
            block->ranges[i] = (struct range){(i * 1024 + 4) * KIB, size};
        block->count = ranges;
        block->free_bytes = ranges * size;
        xs_pool_set_fit(fits, CAPACITY, b, block_fit(block));
    }

    clock_gettime(CLOCK_MONOTONIC, &begin);
    for (p = 0; p < PASSES; ++p)
    {
        unsigned int available = p % block_count;
        struct block *block = &blocks[available];
        uint64_t offset = 0;

        block->ranges[ranges] = (struct range){48 * 1024 * KIB, size};
        ++block->count;
        block->free_bytes += size;
        if (indexed)
            xs_pool_set_fit(fits, CAPACITY, available, xs_pool_range_fit(block->ranges[ranges].start, size));
        b = find(blocks, indexed ? fits : NULL, block_count, CAPACITY, 0, size, alignment, &offset);
        assert(b == available && offset == 48 * 1024 * KIB);
        checksum += b + offset;
        --block->count;
        block->free_bytes -= size;
        if (indexed) xs_pool_set_fit(fits, CAPACITY, available, block_fit(block));
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    printf("%s %s, %u blocks, %u passes, %.3f ms, digest %llu\n", argv[1], argv[2], block_count, PASSES,
            (end.tv_sec - begin.tv_sec) * 1000.0 + (end.tv_nsec - begin.tv_nsec) / 1000000.0,
            (unsigned long long)checksum);
    return 0;
}
