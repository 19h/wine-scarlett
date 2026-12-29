/* Private memory ABI shared by GameOS ntdll, d3d12_xs and xcrdapi. */
#ifndef __WINE_GAMEOS_MEMORY_H
#define __WINE_GAMEOS_MEMORY_H

#include "windef.h"

#define GAMEOS_ENABLE_WRITE_WATCH      0x001500c4u
#define GAMEOS_QUERY_WATCH_ALLOCATIONS 0x001500c8u
#define GAMEOS_NOTIFY_STORAGE_WRITE    0x001500ccu
#define GAMEOS_COLLECT_WRITE_WATCH     0x58530002u
#define GAMEOS_ACQUIRE_PHYSICAL_ALIAS  0x58530003u
#define GAMEOS_RELEASE_PHYSICAL_ALIAS  0x58530004u
#define GAMEOS_CHECK_PHYSICAL_ALIAS    0x58530005u
#define GAMEOS_QUERY_READABLE_RANGES   0x58530006u
#define GAMEOS_QUERY_WATCH_EXTENTS     0x58530007u
#define GAMEOS_ENABLE_PRIVATE_WATCH    0x58530008u
#define GAMEOS_QUERY_PRIVATE_WATCH     0x58530009u
#define GAMEOS_QUERY_PHYSICAL_MAPPINGS 0x5853000au
#define GAMEOS_QUERY_PHYSICAL_WRITES   0x5853000bu
#define GAMEOS_ACQUIRE_PHYSICAL_TILES  0x5853000cu
#define GAMEOS_QUERY_PHYSICAL_ALLOCATIONS 0x5853000du
#define GAMEOS_CHECK_PHYSICAL_ALIASES  0x5853000eu
#define GAMEOS_QUERY_WATCH_SLICES      0x5853000fu
#define GAMEOS_QUERY_PHYSICAL_WRITE_DELTA 0x58530010u
#define GAMEOS_QUERY_WATCH_PLAN        0x58530011u
#define GAMEOS_VALIDATE_PHYSICAL_MAPPINGS 0x58530012u
#define GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH 0x58530013u
#define GAMEOS_QUERY_INDEXED_WATCH_PLAN 0x58530014u
#define GAMEOS_QUERY_GROUPED_WATCH_PLAN 0x58530015u
#define GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY 0x58530016u
#define GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME 0x58530017u
#define GAMEOS_VALIDATE_PHYSICAL_WATCHES 0x58530018u
#define GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME 0x58530019u
#define GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE 0x5853001au
#define GAMEOS_COLLECT_PHYSICAL_WRITE_PROBES 0x5853001bu
#define GAMEOS_DRAIN_TEXTURE_EVENTS    0x5853001cu
#define GAMEOS_PUBLISH_READBACK        0x5853001du
#define GAMEOS_QUERY_PHYSICAL_MIRRORS  0x5853001eu
#define GAMEOS_PRIME_WATCH_SPANS       0x5853001fu
#define GAMEOS_PEEK_PHYSICAL_MIRRORS   0x58530020u
/* As QUERY_READABLE_RANGES, but a returned epoch also certifies that
 * there are no readable runs after the prefix in this reservation. */
#define GAMEOS_QUERY_STAGE_RANGES      0x58530021u
/* Input/output is an array of gameos_watch_sliced_range, each at most 2 MiB.
 * Output is one gameos_read_epoch per range followed by gameos_watch_slice
 * entries. A scan describes readable memory regardless of write-watch. */
#define GAMEOS_QUERY_SCAN_SLICES       0x58530022u
/* Query an already watched private allocation without resetting anyone's
 * write watch. Sequence zero starts an observation. Reread [first,end)
 * relative to the original address before keeping the returned sequence.
 * A sequence is only valid for that same address, length and copy. */
#define GAMEOS_QUERY_PRIVATE_DELTA     0x58530023u
struct gameos_private_delta
{
    UINT64 address;
    UINT64 size;
    UINT64 sequence;
    UINT32 first;
    UINT32 end;
};

/* Begin with a bounded list of 4 KiB PFNs naming 64 KiB XMem pages.
 * On success pages[] holds writable addresses until the matching end.
 * Adjacent PFNs (stride 16) produce adjacent writable frames.
 * End publishes size bytes from the original offset, even when the list
 * or its guest mappings changed. A size of zero only drops the pins. */
#define GAMEOS_BEGIN_STORAGE_WRITE     0x58530024u
#define GAMEOS_END_STORAGE_WRITE       0x58530025u
struct gameos_storage_write
{
    UINT64 cookie;
    UINT32 offset, size;
    UINT64 pages[64];
};

#define GAMEOS_TEX_EVENT_STORAGE       1u
#define GAMEOS_TEX_EVENT_MAP           2u
#define GAMEOS_TEX_EVENT_UNMAP         3u

/* Keep the producer and the XS drain in step. On overflow, each lost
 * kind needs its own visibility repair. Older producers set bit 0. */
#define GAMEOS_TEX_EVENT_CAPACITY      16384u
#define GAMEOS_TEX_EVENT_LOST(kind)    (1u << (kind))
#define GAMEOS_WATCH_GROUP_SIZE 128u
#define GAMEOS_PHYSICAL_MAX_FRAMES 262144u
/* Distinct from an aligned allocation base or zero (mixed/unknown). */
#define GAMEOS_WATCH_INACCESSIBLE      1u

struct gameos_read_range
{
    UINT64 address;
    UINT64 size;
    UINT64 readable; /* ~0 when regular VirtualQuery is required */
};

/* Optional proof for each readable range in a query. The region counter can
 * cover one region, an adjacent pair, or three consecutive regions for a
 * fully readable range up to 4 MiB. Both process-local counters stay
 * valid for the lifetime of Unix NTDLL. A cached result is current while
 * the maximum of the counters matches sequence. */
struct gameos_read_epoch
{
    UINT64 region_address;
    UINT64 global_address;
    UINT64 sequence;
};

/* Destination and epoch are captured together with QUERY_READABLE_RANGES.
 * The caller owns the mapped source and serializes resource reuse through
 * the call. A linear texture's row padding is not part of a GPU write. */
struct gameos_readback
{
    struct gameos_read_epoch epoch;
    UINT64 address;
    UINT64 source;
    UINT32 pitch;
    UINT32 row_bytes;
    UINT32 rows;
    UINT32 reserved;
};

/* The alias retains the original physical frames through VA changes and guest
 * free. The host buffer must be destroyed before its owner releases the cookie. */
struct gameos_physical_alias
{
    UINT64 address;
    UINT64 size;
    UINT64 base;
    UINT64 mapped_size;
    UINT64 offset;
    UINT64 cookie;
};

struct gameos_physical_alias_check
{
    UINT64 cookie;
    LONG status;
    UINT32 reserved;
};

#define GAMEOS_PHYSICAL_ALIASES_TRACK_HOLES 0x1u
#define GAMEOS_PHYSICAL_ALIASES_UNCHANGED   0x2u

/* Start with zero generations and flags. Reuse the returned header only for
 * the same set of still-live cookies. UNCHANGED leaves per-cookie status
 * intact. TRACK_HOLES tells the check to also validate reservation changes. */
struct gameos_physical_alias_batch
{
    UINT64 mapping_generation;
    UINT64 protection_generation;
    UINT32 count;
    UINT32 flags;
    struct gameos_physical_alias_check checks[];
};

#define GAMEOS_PHYSICAL_ALIAS_REGIONS 4096u

/* Optional in/out buffer for CHECK_PHYSICAL_ALIASES. Initialize to zero
 * and retain it with the same batch and live cookies. */
struct gameos_physical_alias_index
{
    UINT64 generation;
    UINT64 regions[GAMEOS_PHYSICAL_ALIAS_REGIONS / 64];
};

/* Optional ACQUIRE_PHYSICAL_ALIAS output. Each entry identifies one backing
 * frame in virtual window order. The physical ID stays reserved for the
 * lease, and its byte offset in the physical pool is ID * frame_size.
 * A header-only output reports the required frame count without a lease. */
struct gameos_physical_frame_map
{
    UINT32 frame_size;
    UINT32 frame_count;
    UINT32 frames[];
};

/* A tile with frame zero covers a hole in the guest window. A nonzero frame
 * retains its physical identity until the lease is released. allocation
 * distinguishes PFN reuse. With ACQUIRE_PHYSICAL_TILES_BY_FRAME the lease
 * returns the process-wide physical pool base and extent. Read only the entries
 * pinned by this lease, at base + frame * frame_size. offset is the guest view's
 * intra-frame offset. ACQUIRE_PHYSICAL_TILES returns a contiguous CPU alias. */
struct gameos_physical_tile
{
    UINT32 frame;
    UINT32 pages;
    UINT64 allocation;
};

#define GAMEOS_PHYSICAL_TILES_RESERVED 1u
struct gameos_physical_tiles
{
    UINT32 frame_size;
    UINT32 frame_count;
    UINT32 flags; /* The entire range is an explicit user-physical reservation. */
    UINT32 reserved;
    struct gameos_physical_tile tiles[];
};

struct gameos_physical_tile_change
{
    UINT32 index;
    UINT32 reserved;
    struct gameos_physical_tile tile;
};

/* Refresh a live frame-indexed alias in place. Its cookie and pool base stay
 * fixed. Hold retired_cookie through the last GPU use of the replaced frames
 * and release it with RELEASE_PHYSICAL_ALIAS. A short buffer or an error
 * leaves the existing alias and pins intact. */
struct gameos_physical_tile_changes
{
    UINT64 retired_cookie;
    UINT32 count;
    UINT32 reserved;
    struct gameos_physical_tile_change changes[];
};

/* QUERY_PHYSICAL_ALLOCATIONS overwrites allocation with the current guest
 * allocation identity, or zero when the frame has been freed. */
struct gameos_physical_allocation
{
    UINT32 frame;
    UINT32 reserved;
    UINT64 allocation;
};

/* Query the guest VA mappings for a sorted set of distinct, leased frames.
 * The caller may reuse a complete result while keeping the same frames
 * leased and passing its generation with the same frame set. If unchanged,
 * the call returns the same generation and a zero mapping count. */
struct gameos_physical_mapping_query
{
    UINT64 generation;
    UINT32 frame_count;
    UINT32 frames[];
};

struct gameos_physical_mapping
{
    UINT64 address;
    UINT32 frame;
    UINT32 pages; /* bit 0 represents the first guest page of the frame */
};

/* A short output reports the required mapping_count without a result the
 * caller can cache. Only guest VAs are returned, excluding host leases. */
struct gameos_physical_mappings
{
    UINT64 generation;
    UINT32 mapping_count;
    UINT32 page_size;
    struct gameos_physical_mapping mappings[];
};

/* Validate a complete mapping query for the same continuously leased
 * frame set. Success returns a new generation. STATUS_RETRY requires a
 * fresh enumeration because a relevant mapping may have changed.
 * VALIDATE_PHYSICAL_WATCHES also accepts full-frame replacements within
 * the leased set. Use it only to reuse a plan that watches every listed
 * alias in full. Validate exact mappings after collecting the watches. */
struct gameos_physical_mapping_index
{
    UINT64 generation;
    UINT64 frames[GAMEOS_PHYSICAL_MAX_FRAMES / 64];
};

struct gameos_physical_write
{
    UINT32 frame;
    UINT32 pages; /* output mask of guest pages to compare against the upload shadow */
};

/* Collect write-watch results from all guest aliases before querying. Compare
 * unwatchable aliases separately. This query preserves the recorded writes
 * for other consumers. Pass zero for an initial snapshot and advance epoch
 * only after staging the reported pages. STATUS_RETRY means a batch is
 * still collecting write-watch results.
 * WRITE_DELTA takes a sorted array of distinct leased frame IDs separately
 * and writes only nonzero masks. The caller must provide room for every
 * input frame. Only epoch is read from the output.
 * WRITE_HISTORY takes a GAMEOS_PHYSICAL_MAX_FRAMES-bit mask of leased
 * frames, in UINT64 words. The result is in last-publication order.
 * Watch reports for a frame can share its epoch until a query observes
 * it. The history query may report STATUS_RETRY when the epoch is zero
 * or its history is too old. Use WRITE_DELTA for those cases. */
struct gameos_physical_writes
{
    UINT64 epoch;
    UINT32 frame_count;
    struct gameos_physical_write frames[];
};

struct gameos_watch_interval
{
    UINT64 start;
    UINT64 end;
    UINT32 first;
    UINT32 count;
};

#define GAMEOS_PHYSICAL_WATCH_RECHECK_MAX 64u

/* Full, sorted, disjoint watch coverage from the previous mapping
 * generation, with the corresponding frame membership. The caller passes
 * its current membership and the previous generation as an in/out mapping
 * index. A successful validation advances the generation and proves that
 * the same intervals still cover exactly the current frame set. Frames in
 * both sets that lost their lease in the interim must be listed for recheck. */
struct gameos_physical_watch_coverage
{
    UINT64 frames[GAMEOS_PHYSICAL_MAX_FRAMES / 64];
    UINT32 recheck_count, reserved;
    UINT32 recheck_frames[GAMEOS_PHYSICAL_WATCH_RECHECK_MAX];
    struct gameos_watch_interval ranges[];
};

struct gameos_watch_batch
{
    UINT32 requested;
    UINT32 completed;
    struct gameos_watch_interval intervals[256];
    UINT64 pages[4096];
};

/* COLLECT_PHYSICAL_WRITE_PROBES also allows a read-only scan to report
 * dirty pages. Those pages remain dirty in the kernel. Use this only
 * when the physical journal and byte comparisons consume the results. */

/* QUERY_PHYSICAL_MIRRORS accepts up to 128 ranges (allocation_base unused)
 * and returns a gameos_read_epoch per range for the physical content of
 * at most 64 KiB. Zero means no proof. Read the full range after acquiring
 * the epoch and recheck both counters before relying on the mirror. This
 * proof is independent of readable layout and never consumes write watch.
 * PEEK_PHYSICAL_MIRRORS has the same format, but only reports frames
 * already protected. It never arms a new frame or alters page access. */
struct gameos_watch_range
{
    UINT64 address;
    UINT64 size;
    UINT64 allocation_base;
};

/* Optional GAMEOS_QUERY_PRIVATE_WATCH result for each requested range.
 * Zero generation on the first query. On a repeat with the previous
 * generation and allocation_base, unchanged certifies that no layout
 * mutation overlapped the range since that query. */
struct gameos_private_watch_epoch
{
    struct gameos_read_epoch layout;
    UINT64 generation;
    UINT32 unchanged;
    UINT32 reserved;
};

/* A result of zero slices describes an inaccessible range. ~0u means the
 * range needs the caller's ordinary query path, including when the output
 * array cannot hold all its slices. Slices never span allocation boundaries. */
struct gameos_watch_sliced_range
{
    UINT64 address;
    UINT64 size;
    UINT32 first;
    UINT32 count;
};

struct gameos_watch_slice
{
    UINT64 start;
    UINT64 end;
    UINT64 allocation_base;
};

/* A caller reusing the plan keeps the same ordered addresses, sizes and
 * output array. Clear validated_generation to request fresh classification. */
struct gameos_watch_plan
{
    UINT64 validated_generation;
    UINT64 classified_generation;
    UINT64 first_page, end_page;
    struct gameos_watch_sliced_range ranges[];
};

struct gameos_watch_span
{
    UINT64 start, end;
};

/* Followed by gameos_watch_plan and its ranges. At span_offset, the
 * caller supplies the sorted, disjoint page coverage of those ranges,
 * including inaccessible pages. Keep the coverage with the saved plan. */
struct gameos_indexed_watch_plan
{
    UINT32 range_count, span_count;
    UINT32 span_offset, reserved;
};

/* The grouped query takes a watch plan and returns three slice slots per
 * input range followed by one state per group, with global slice indices
 * in the plan's ranges. Keep both buffers between
 * queries. Changing any input range clears its group and plan validation
 * generations. Changing the range count clears all validation generations. */
struct gameos_watch_group
{
    UINT64 validated_generation;
    UINT64 first_page, end_page;
    UINT32 slice_count;
    UINT32 changed; /* Set by GameOS when the slices change, cleared by the caller. */
};

struct gameos_texture_event
{
    UINT64 start;
    UINT64 end;
    UINT32 kind;
    UINT32 pad;
};

struct gameos_texture_event_batch
{
    UINT32 count;
    UINT32 overflow;
    struct gameos_texture_event events[];
};

#endif
