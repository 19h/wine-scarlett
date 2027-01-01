/* Independent of the Vulkan driver and the number of queues on the test host. */
#include <stdio.h>
#include "queue_sync.h"

#define EXPECT(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int skewed(uint64_t lead)
{
    struct xs_queue_sync fast = { .submitted = lead }, slow = {0};

    xs_queue_sync_submit(&fast, 0, true, false);
    EXPECT(xs_queue_sync_wait(&slow, &fast, true, true, false) == lead + 1);
    xs_queue_sync_submit(&slow, lead + 1, true, false);
    /* fast's own upload at lead + 1 did not wait for slow's first upload. */
    EXPECT(xs_queue_sync_wait(&fast, &slow, false, true, false) == 1);
    xs_queue_sync_submit(&fast, 1, false, false);
    EXPECT(!xs_queue_sync_wait(&fast, &slow, false, true, false));

    /* A label wait covers earlier uploads, and a later upload orders all reads. */
    xs_queue_sync_submit(&slow, 0, false, true);
    EXPECT(!xs_queue_sync_wait(&fast, &slow, false, true, false));
    EXPECT(xs_queue_sync_wait(&fast, &slow, false, true, true) == 2);
    xs_queue_sync_submit(&fast, 2, false, false);
    EXPECT(!xs_queue_sync_wait(&fast, &slow, true, true, true));
    xs_queue_sync_submit(&slow, 0, false, false);
    EXPECT(xs_queue_sync_wait(&fast, &slow, true, true, false) == 3);
    EXPECT(!xs_queue_sync_wait(&fast, &slow, true, false, false));
    xs_queue_sync_submit(&fast, 3, true, true);
    EXPECT(xs_queue_sync_wait(&slow, &fast, false, true, false) == lead + 4);
    EXPECT(xs_queue_sync_wait(&slow, &fast, false, true, true) == lead + 4);
    return 0;
}

/* Model two streams of submitted packets and the producer packet index
 * covered by each consumer. Check all short schedules in both directions. */
struct stream
{
    struct xs_queue_sync sync;
    unsigned int last, seen, writes, marks;
};

static int interleave(const struct stream *streams, unsigned int depth)
{
    unsigned int i;

    if (!depth) return 0;
    for (i = 0; i < 16; ++i)
    {
        struct stream next[2] = {streams[0], streams[1]};
        struct stream *dst = next + (i & 1), *src = next + !(i & 1);
        bool upload = i & 2, labels = i & 4, waits = i & 8;
        uint64_t value = xs_queue_sync_wait(&dst->sync, &src->sync, upload, true, waits);
        unsigned int required = upload ? src->last : src->writes;

        if (waits && src->marks > required) required = src->marks;
        EXPECT(value == (required > dst->seen ? required : 0));
        if (value) dst->seen = value;
        ++dst->last;
        if (upload) dst->writes = dst->last;
        if (labels) dst->marks = dst->last;
        xs_queue_sync_submit(&dst->sync, value, upload, labels);
        EXPECT(dst->sync.submitted == dst->last);
        if (interleave(next, depth - 1)) return 1;
    }
    return 0;
}

int main(void)
{
    const struct stream streams[2] = {0};

    if (skewed(0) || skewed(1000) || skewed(UINT64_C(1) << 40) || interleave(streams, 5))
        return 1;
    puts("queue sync: skewed counters and all five-packet schedules passed");
    return 0;
}
