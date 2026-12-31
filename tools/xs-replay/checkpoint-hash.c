/* Optional native helper for offline queue checkpoint cache lookups. */
#include <stdint.h>
#include <stddef.h>

uint64_t xs_checkpoint_hash(const unsigned char *data, size_t size)
{
    uint64_t value = UINT64_C(14695981039346656037);

    while (size--)
        value = (value ^ *data++) * UINT64_C(1099511628211);
    return value;
}
